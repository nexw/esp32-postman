/*
 * ws_link.c - thin wrapper around esp_websocket_client (vendor component)
 *
 * Connection policy:
 *  - auto-reconnect ON (fixed 5 s interval, esp_websocket_client built-in;
 *    exponential backoff is a later refinement)
 *  - reconnect also after a clean server CLOSE (enable_close_reconnect)
 *  - protocol-level ping every 10 s with 30 s pong timeout
 * The component posts events on its own client task; all receive/send
 * callbacks below therefore run on that task.
 */
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_crt_bundle.h"
#include "esp_websocket_client.h"

#include "logging.h"
#include "config.h"
#include "ws_link.h"

LOG_TAG_DEF("ws_link");

/* RFC 6455 opcodes */
#define WS_OP_CONT  0x0
#define WS_OP_TEXT  0x1
#define WS_OP_BIN   0x2

struct ws_link {
    char uri[CFG_MAX_URL_LEN + 1];
    char auth_hdr[CFG_MAX_TOKEN_LEN + 32];  /* "Authorization: Bearer x\r\n" */
    bool tls_skip;
    esp_websocket_client_handle_t client;
    volatile bool connected;

    ws_link_cb_t cb;
    void *ctx;

    /* fragment assembly (client task context only) */
    char   *msg;
    size_t  msg_cap;
    size_t  msg_len;
    size_t  msg_total;
    bool    dropping;
    size_t  drop_remain;
};

static void reset_assembly(ws_link_t *l)
{
    free(l->msg);
    l->msg = NULL;
    l->msg_cap = l->msg_len = l->msg_total = 0;
    l->dropping = false;
    l->drop_remain = 0;
}

/* ------------------------------------------------------------------ */
/* Event handler                                                       */
/* ------------------------------------------------------------------ */

static void on_ws_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    ws_link_t *l = arg;
    esp_websocket_event_data_t *d = data;

    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        LOGI("connected to %s", l->uri);
        l->connected = true;
        reset_assembly(l);
        if (l->cb) {
            l->cb(WS_EVT_CONNECTED, NULL, 0, l->ctx);
        }
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
        if (l->connected) {
            LOGW("disconnected from %s (auto-reconnect in %d ms)",
                 l->uri, CFG_WS_RECONNECT_MS);
            l->connected = false;
            reset_assembly(l);
            if (l->cb) {
                l->cb(WS_EVT_DISCONNECTED, NULL, 0, l->ctx);
            }
        }
        break;

    case WEBSOCKET_EVENT_CLOSED:
        LOGW("connection closed cleanly by peer (status=%d)",
             d ? d->close_status_code : 0);
        break;

    case WEBSOCKET_EVENT_ERROR:
        if (d) {
            LOGW("ws error: type=%d esp_err=0x%x tls_stack=%d handshake_http=%d "
                 "sock_errno=%d", (int)d->error_handle.error_type,
                 (unsigned)d->error_handle.esp_tls_last_esp_err,
                 d->error_handle.esp_tls_stack_err,
                 d->error_handle.esp_ws_handshake_status_code,
                 d->error_handle.esp_transport_sock_errno);
        }
        break;

    case WEBSOCKET_EVENT_DATA:
        if (!d || d->data_len <= 0) {
            break;
        }
        if (d->op_code == WS_OP_BIN) {
            LOGW("ignoring binary frame (len=%d)", d->data_len);
            break;
        }
        if (d->op_code != WS_OP_TEXT && d->op_code != WS_OP_CONT) {
            break;  /* control frames are handled by the transport */
        }
        LOGD("rx data op=0x%02x len=%d off=%d total=%d fin=%d",
             d->op_code, d->data_len, d->payload_offset, d->payload_len,
             (int)d->fin);

        /* oversized message: drop until its end */
        if (l->dropping) {
            l->drop_remain -= (size_t)d->data_len;
            if (l->drop_remain <= 0 || d->fin) {
                LOGW("dropped oversized ws message (total=%d)",
                     d->payload_len);
                l->dropping = false;
                reset_assembly(l);
            }
            break;
        }

        /* start of a new message */
        if (!l->msg) {
            size_t total = d->payload_len > 0 ? (size_t)d->payload_len
                                              : (size_t)d->data_len;
            if (total > CFG_WS_MAX_MSG) {
                LOGW("ws message too large (%u bytes, cap %d), dropping",
                     (unsigned)total, CFG_WS_MAX_MSG);
                l->dropping = true;
                l->drop_remain = total - (size_t)d->data_len;
                break;
            }
            l->msg_total = total;
            l->msg_cap = total + 1;
            l->msg = malloc(l->msg_cap);
            if (!l->msg) {
                LOGW("OOM for ws message (%u bytes)", (unsigned)l->msg_cap);
                l->dropping = true;
                l->drop_remain = total;
                break;
            }
            l->msg_len = 0;
        }

        /* append this fragment (never overflow) */
        size_t n = (size_t)d->data_len;
        if (n > l->msg_cap - l->msg_len - 1) {
            n = l->msg_cap - l->msg_len - 1;
        }
        if (n > 0) {
            memcpy(l->msg + l->msg_len, d->data_ptr, n);
            l->msg_len += n;
        }

        /* complete when the final fragment arrived and we have it all */
        bool complete = d->fin;
        if (l->msg_total > 0 && l->msg_len >= l->msg_total) {
            complete = true;
        }
        if (complete && l->msg) {
            l->msg[l->msg_len] = '\0';
            char *m = l->msg;
            size_t mlen = l->msg_len;
            l->msg = NULL;
            l->msg_cap = l->msg_len = l->msg_total = 0;
            if (mlen > 0 && l->cb) {
                l->cb(WS_EVT_RX_TEXT, m, (int)mlen, l->ctx);
            }
            free(m);
        }
        break;

    default:
        break;
    }
}

/* ------------------------------------------------------------------ */

ws_link_t *ws_link_create(const char *uri, const char *bearer_token,
                          bool tls_skip_verify)
{
    if (!uri || uri[0] == '\0') {
        return NULL;
    }
    if (strncmp(uri, "ws://", 5) != 0 && strncmp(uri, "wss://", 6) != 0) {
        LOGW("unsupported ws uri scheme: %.24s", uri);
        return NULL;
    }

    ws_link_t *l = calloc(1, sizeof(*l));
    if (!l) {
        return NULL;
    }
    snprintf(l->uri, sizeof(l->uri), "%s", uri);
    l->tls_skip = tls_skip_verify;

    if (bearer_token && bearer_token[0] != '\0') {
        snprintf(l->auth_hdr, sizeof(l->auth_hdr),
                 "Authorization: Bearer %s\r\n", bearer_token);
    }
    return l;
}

void ws_link_set_cb(ws_link_t *l, ws_link_cb_t cb, void *ctx)
{
    if (!l) {
        return;
    }
    l->cb = cb;
    l->ctx = ctx;
}

esp_err_t ws_link_start(ws_link_t *l)
{
    if (!l || l->client) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_websocket_client_config_t cfg = {0};
    cfg.uri = l->uri;
    cfg.headers = l->auth_hdr[0] ? l->auth_hdr : NULL;
    cfg.buffer_size = CFG_WS_BUFFER_SIZE;
    cfg.task_stack = CFG_WS_TASK_STACK;
    cfg.network_timeout_ms = CFG_WS_NETWORK_TIMEOUT_MS;
    cfg.reconnect_timeout_ms = CFG_WS_RECONNECT_MS;
    cfg.disable_auto_reconnect = false;
    cfg.enable_close_reconnect = true;
    cfg.ping_interval_sec = CFG_WS_PING_INTERVAL_S;
    cfg.pingpong_timeout_sec = CFG_WS_PINGPONG_TIMEOUT_S;
    cfg.disable_pingpong_discon = false;
    /* TLS policy: keep hostname/SNI enabled ALWAYS (servers reject handshakes
     * without SNI). Verification is controlled separately:
     *  - tls_skip=true : no cert verification (CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY)
     *  - tls_skip=false: verify against the built-in CA bundle
     * Do NOT set skip_cert_common_name_check (it would also kill SNI). */
    cfg.skip_cert_common_name_check = false;
    cfg.crt_bundle_attach = l->tls_skip ? NULL : esp_crt_bundle_attach;

    l->client = esp_websocket_client_init(&cfg);
    if (!l->client) {
        LOGE("esp_websocket_client_init failed");
        return ESP_FAIL;
    }
    esp_err_t err = esp_websocket_register_events(l->client,
                                                  WEBSOCKET_EVENT_ANY,
                                                  &on_ws_event, l);
    if (err != ESP_OK) {
        LOGE("register events failed: %s", esp_err_to_name(err));
        esp_websocket_client_destroy(l->client);
        l->client = NULL;
        return err;
    }
    err = esp_websocket_client_start(l->client);
    if (err != ESP_OK) {
        LOGE("start failed: %s", esp_err_to_name(err));
        esp_websocket_client_destroy(l->client);
        l->client = NULL;
        return err;
    }
    LOGI("ws link task started (%s)", l->uri);
    return ESP_OK;
}

esp_err_t ws_link_send_text(ws_link_t *l, const char *data, int len)
{
    if (!l || !l->client) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!l->connected) {
        return ESP_ERR_INVALID_STATE;
    }
    int r = esp_websocket_client_send_text(l->client, data, len,
                                           pdMS_TO_TICKS(5000));
    return r >= 0 ? ESP_OK : ESP_FAIL;
}

bool ws_link_connected(const ws_link_t *l)
{
    return l && l->connected;
}

void ws_link_destroy(ws_link_t *l)
{
    if (!l) {
        return;
    }
    if (l->client) {
        esp_websocket_client_destroy(l->client);
        l->client = NULL;
    }
    l->connected = false;
    reset_assembly(l);
    free(l);
}
