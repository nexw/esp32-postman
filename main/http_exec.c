/*
 * http_exec.c - single-flight HTTP/1.1 executor (protocol v3)
 *
 * Contract (docs/ESP32_Postman_WS_协议v3.md):
 *  - task:   {"v":3,"type":"task","id":..,
 *             "http":{method,url,headers{},body,timeout_ms?}}
 *  - result: {"v":3,"type":"result","id":..,"status":HTTP code,
 *             "headers":["Name: value"],"body":..,"truncated":bool}
 *  - fail:   {"v":3,"type":"result","id":..,"status":0,"error":"..."}
 *
 * Stateless by design: a result that cannot be sent is dropped; there is
 * no device-side outbox or retry. The server owns correlation and timeouts.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "cJSON.h"

#include "logging.h"
#include "config.h"
#include "http_exec.h"

LOG_TAG_DEF("http_exec");

#define EXEC_TASK_PRIO 6

typedef struct {
    char method[16];
    char id[CFG_MAX_RID_LEN];
    char url[CFG_MAX_URL_LEN + 1];
    int  timeout_ms;
} job_t;

/* Response collector fed by esp_http_client events. */
typedef struct {
    char  *body;
    size_t body_cap;
    size_t body_len;
    bool   body_trunc;
    char   hdrs[CFG_HTTP_RESP_HDR_MAX][CFG_HTTP_RESP_HDR_LINE_MAX];
    int    hdr_count;
    bool   hdr_trunc;
} resp_t;

static QueueHandle_t s_queue;
static atomic_bool s_busy;
static bool s_tls_skip = false;
static http_exec_send_cb_t s_send_fn = NULL;
static void *s_send_ctx = NULL;

/* Send a built frame; consumes root. Best effort: when the link is down the
 * frame is dropped (server-side pending times out). */
static void send_frame(cJSON *root)
{
    if (!root) {
        return;
    }
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt) {
        LOGE("cJSON_Print failed");
        return;
    }
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (s_send_fn) {
        err = s_send_fn(txt, (int)strlen(txt), s_send_ctx);
    }
    if (err != ESP_OK) {
        LOGW("result send failed (%s), dropped: %.100s",
             esp_err_to_name(err), txt);
    }
    free(txt);
}

/* v3 result failure frame (status:0 + error). */
static void reply_http_fail(const char *id, const char *error)
{
    cJSON *r = cJSON_CreateObject();
    if (!r) {
        return;
    }
    cJSON_AddNumberToObject(r, "v", 3);
    cJSON_AddStringToObject(r, "type", "result");
    cJSON_AddStringToObject(r, "id", id);
    cJSON_AddNumberToObject(r, "status", 0);
    cJSON_AddStringToObject(r, "error", error);
    LOGW("http task failed: id=%s error=%s", id, error);
    send_frame(r);
}

/* ------------------------------------------------------------------ */
/* Response collection (event handler, same task as perform)           */
/* ------------------------------------------------------------------ */

static void resp_init(resp_t *resp)
{
    memset(resp, 0, sizeof(*resp));
    resp->body_cap = CFG_HTTP_RESP_BODY_MAX;
    resp->body = malloc(resp->body_cap + 1);
    if (!resp->body) {
        resp->body_cap = 0;
    }
}

static void resp_free(resp_t *resp)
{
    free(resp->body);
    resp->body = NULL;
}

static void resp_add_header(resp_t *resp, const char *key, const char *value)
{
    if (resp->hdr_count >= CFG_HTTP_RESP_HDR_MAX) {
        resp->hdr_trunc = true;
        return;
    }
    char *line = resp->hdrs[resp->hdr_count];
    int n = snprintf(line, CFG_HTTP_RESP_HDR_LINE_MAX, "%s: %s",
                     key ? key : "", value ? value : "");
    if (n >= CFG_HTTP_RESP_HDR_LINE_MAX) {
        resp->hdr_trunc = true;  /* line trimmed to fit */
    }
    resp->hdr_count++;
}

static void resp_add_body(resp_t *resp, const char *data, int len)
{
    if (!resp->body || resp->body_cap == 0) {
        resp->body_trunc = true;
        return;
    }
    if (resp->body_len + (size_t)len > resp->body_cap) {
        size_t n = resp->body_cap - resp->body_len;
        if (n > 0) {
            memcpy(resp->body + resp->body_len, data, n);
            resp->body_len += n;
        }
        resp->body_trunc = true;
        return;
    }
    memcpy(resp->body + resp->body_len, data, (size_t)len);
    resp->body_len += (size_t)len;
}

static esp_err_t on_http_event(esp_http_client_event_t *evt)
{
    resp_t *resp = evt->user_data;
    switch (evt->event_id) {
    case HTTP_EVENT_ON_HEADER:
        resp_add_header(resp, evt->header_key, evt->header_value);
        break;
    case HTTP_EVENT_ON_DATA:
        if (evt->data && evt->data_len > 0) {
            resp_add_body(resp, evt->data, evt->data_len);
        }
        break;
    default:
        break;
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Task validation + execution                                         */
/* ------------------------------------------------------------------ */

static bool method_from_str(const char *s, esp_http_client_method_t *out)
{
    struct { const char *name; esp_http_client_method_t m; } map[] = {
        { "GET",     HTTP_METHOD_GET },
        { "POST",    HTTP_METHOD_POST },
        { "PUT",     HTTP_METHOD_PUT },
        { "PATCH",   HTTP_METHOD_PATCH },
        { "DELETE",  HTTP_METHOD_DELETE },
        { "HEAD",    HTTP_METHOD_HEAD },
        { "OPTIONS", HTTP_METHOD_OPTIONS },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (strcmp(s, map[i].name) == 0) {
            *out = map[i].m;
            return true;
        }
    }
    return false;
}

static const char *err_name(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_HTTP_CONNECT:
    case ESP_ERR_HTTP_CONNECTING:
        return "connect";           /* DNS failure is indistinguishable */
    case ESP_ERR_HTTP_READ_TIMEOUT:
    case ESP_ERR_HTTP_EAGAIN:
    case ESP_ERR_HTTP_WRITE_DATA:
        return "timeout";
    case ESP_ERR_HTTP_INVALID_TRANSPORT:
        return "bad_url";
    default:
        return "internal";
    }
}

/* ------------------------------------------------------------------ */

static void run_task(cJSON *task)
{
    /* ---- id (already checked by main; defensive) ---- */
    const char *id = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(task, "id"));
    if (!id || id[0] == '\0') {
        LOGW("task without id dropped");
        return;
    }
    job_t job;
    memset(&job, 0, sizeof(job));
    snprintf(job.id, sizeof(job.id), "%s", id);

    /* ---- http object ---- */
    cJSON *http = cJSON_GetObjectItemCaseSensitive(task, "http");
    if (!http || !cJSON_IsObject(http)) {
        reply_http_fail(job.id, "bad_request");
        return;
    }

    /* ---- method ---- */
    const char *method = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(http, "method"));
    esp_http_client_method_t method_enum;
    if (!method || !method_from_str(method, &method_enum)) {
        reply_http_fail(job.id, "unsupported_method");
        return;
    }
    snprintf(job.method, sizeof(job.method), "%s", method);

    /* ---- url (http/https only) ---- */
    const char *url = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(http, "url"));
    if (!url || url[0] == '\0' || strlen(url) >= sizeof(job.url)
        || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
        reply_http_fail(job.id, "bad_url");
        return;
    }
    snprintf(job.url, sizeof(job.url), "%s", url);

    /* ---- timeout_ms (optional, clamped) ---- */
    cJSON *tmo = cJSON_GetObjectItemCaseSensitive(http, "timeout_ms");
    job.timeout_ms = CFG_HTTP_DEFAULT_TIMEOUT_MS;
    if (tmo) {
        if (!cJSON_IsNumber(tmo)) {
            reply_http_fail(job.id, "bad_request");
            return;
        }
        int t = (int)tmo->valuedouble;
        if (t < 500) {
            t = 500;
        }
        if (t > 120000) {
            t = 120000;
        }
        job.timeout_ms = t;
    }

    /* ---- headers (optional object; validate + cap) ---- */
    cJSON *hdr_obj = cJSON_GetObjectItemCaseSensitive(http, "headers");
    if (hdr_obj && !cJSON_IsObject(hdr_obj)) {
        reply_http_fail(job.id, "bad_request");
        return;
    }
    int hdr_count = 0;
    if (hdr_obj) {
        for (cJSON *it = hdr_obj->child; it; it = it->next) {
            if (!it->string || !cJSON_IsString(it)
                || strlen(it->string) > CFG_HTTP_REQ_HDR_NAME_MAX
                || strlen(it->valuestring) > CFG_HTTP_REQ_HDR_VAL_MAX) {
                reply_http_fail(job.id, "bad_request");
                return;
            }
            hdr_count++;
        }
        if (hdr_count > CFG_HTTP_REQ_HEADERS_MAX) {
            reply_http_fail(job.id, "bad_request");
            return;
        }
    }

    /* ---- body (optional): string, or any JSON value (object/array/number/
     * bool) which we serialize to its compact JSON text. Cap unchanged
     * (CFG_HTTP_TASK_BODY_MAX applies to the serialized length). ---- */
    cJSON *body_item = cJSON_GetObjectItemCaseSensitive(http, "body");
    const char *body = NULL;
    char *body_buf = NULL;   /* owned serialization when body_item is not a string */
    int body_len = 0;
    if (body_item) {
        if (cJSON_IsString(body_item)) {
            body = body_item->valuestring;
        } else {
            body_buf = cJSON_PrintUnformatted(body_item);
            if (!body_buf) {
                LOGE("body serialization OOM");
                reply_http_fail(job.id, "internal");
                return;
            }
            body = body_buf;
        }
        body_len = (int)strlen(body);
        if (body_len > CFG_HTTP_TASK_BODY_MAX) {
            reply_http_fail(job.id, "too_large");
            free(body_buf);
            return;
        }
    }

    /* ---- build the HTTP client and execute ---- */
    resp_t resp;
    resp_init(&resp);

    esp_http_client_config_t cfg = {0};
    cfg.url = job.url;
    cfg.method = method_enum;
    cfg.timeout_ms = job.timeout_ms;
    cfg.event_handler = on_http_event;
    cfg.user_data = &resp;
    /* Same TLS policy as the WS link: keep SNI, gate verification only */
    cfg.skip_cert_common_name_check = false;
    cfg.crt_bundle_attach = s_tls_skip ? NULL : esp_crt_bundle_attach;
    cfg.disable_auto_redirect = true;   /* report 3xx as-is to the server */
    cfg.max_redirection_count = 0;
    cfg.buffer_size = 4096;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        LOGE("esp_http_client_init failed");
        resp_free(&resp);
        free(body_buf);
        reply_http_fail(job.id, "internal");
        return;
    }

    /* headers (validated above; set in document order) */
    if (hdr_obj) {
        for (cJSON *it = hdr_obj->child; it; it = it->next) {
            esp_http_client_set_header(client, it->string, it->valuestring);
        }
    }

    /* body */
    if (body && body_len > 0) {
        esp_http_client_set_post_field(client, body, body_len);
    }

    LOGI("exec http: %s %s (id=%s, timeout=%dms)", job.method,
         job.url, job.id, job.timeout_ms);
    esp_err_t err = esp_http_client_perform(client);

    if (err == ESP_OK) {
        int status = esp_http_client_get_status_code(client);
        if (resp.body) {
            resp.body[resp.body_len] = '\0';  /* cJSON needs a C string */
        }
        LOGI("http done: id=%s status=%d body=%d bytes"
             "%s%s", job.id, status, (int)resp.body_len,
             resp.body_trunc ? " (truncated)" : "",
             resp.hdr_trunc ? " (headers truncated)" : "");

        cJSON *r = cJSON_CreateObject();
        if (r) {
            cJSON_AddNumberToObject(r, "v", 3);
            cJSON_AddStringToObject(r, "type", "result");
            cJSON_AddStringToObject(r, "id", job.id);
            cJSON_AddNumberToObject(r, "status", status);

            cJSON *hdrs = cJSON_CreateArray();
            if (hdrs) {
                for (int i = 0; i < resp.hdr_count; i++) {
                    cJSON_AddItemToArray(hdrs, cJSON_CreateString(resp.hdrs[i]));
                }
                cJSON_AddItemToObject(r, "headers", hdrs);
            }
            bool truncated = resp.body_trunc || resp.hdr_trunc;
            cJSON_AddItemToObject(r, "body",
                cJSON_CreateString(resp.body ? resp.body : ""));
            cJSON_AddBoolToObject(r, "truncated", truncated);
            send_frame(r);
        }
    } else {
        /* TLS failure surfaces as a mbedtls error on the client */
        int tls_err = 0, tls_flags = 0;
        esp_http_client_get_and_clear_last_tls_error(client, &tls_err, &tls_flags);
        const char *why = (tls_err != 0) ? "tls" : err_name(err);
        LOGW("http failed: id=%s esp_err=0x%x (%s) tls_err=%d",
             job.id, err, esp_err_to_name(err), tls_err);
        reply_http_fail(job.id, why);
    }

    esp_http_client_cleanup(client);
    resp_free(&resp);
    free(body_buf);   /* owned only when body was serialized from JSON */
}

static void exec_task(void *arg)
{
    (void)arg;
    LOGI("http executor task started");
    for (;;) {
        cJSON *task = NULL;
        if (xQueueReceive(s_queue, &task, portMAX_DELAY) != pdTRUE || !task) {
            continue;
        }
        run_task(task);
        cJSON_Delete(task);
        atomic_store(&s_busy, false);
    }
}

/* ------------------------------------------------------------------ */

esp_err_t http_exec_init(bool tls_skip)
{
    if (s_queue) {
        return ESP_OK;
    }
    s_tls_skip = tls_skip;
    atomic_init(&s_busy, false);
    s_queue = xQueueCreate(1, sizeof(cJSON *));
    if (!s_queue) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(exec_task, "http_exec", CFG_HTTP_EXEC_STACK, NULL,
                    EXEC_TASK_PRIO, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    LOGI("http executor ready (tls_skip=%d)", (int)s_tls_skip);
    return ESP_OK;
}

esp_err_t http_exec_set_sender(http_exec_send_cb_t send_fn, void *ctx)
{
    s_send_fn = send_fn;
    s_send_ctx = ctx;
    return ESP_OK;
}

esp_err_t http_exec_submit(cJSON *task_root)
{
    if (!task_root || !s_queue) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Claim the single flight slot before queueing: closes the window where
     * two tasks both pass a plain busy check. */
    if (atomic_exchange(&s_busy, true)) {
        return ESP_ERR_INVALID_STATE;   /* caller replies busy */
    }
    if (xQueueSend(s_queue, &task_root, 0) != pdTRUE) {
        atomic_store(&s_busy, false);
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

bool http_exec_busy(void)
{
    return atomic_load(&s_busy);
}
