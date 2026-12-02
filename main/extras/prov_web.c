/*
 * prov_web.c - AP web provisioning (M4)
 *
 * - softAP: "ESP-Postman-<MAC6>", open or WPA2 (Kconfig PM_PROV_AP_PSK)
 * - captive portal: UDP :53 answers every A query with 192.168.4.1,
 *   esp_http_server serves the config page on every path
 * - save (POST /save, urlencoded form) -> NVS cfg keys -> esp_restart()
 *
 * The page is served in UTF-8 and shows device_id / MAC / firmware.
 */
#include "sdkconfig.h"

#if CONFIG_PM_EXTRAS_ENABLE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "lwip/sockets.h"
#include "lwip/def.h"

#include "logging.h"
#include "config.h"
#include "storage.h"
#include "prov_web.h"

LOG_TAG_DEF("prov_web");

#define AP_GW_IP  IPADDR2VAL(192, 168, 4, 1)
#define DNS_TASK_STACK 3072
#define DNS_TASK_PRIO  5
#define HTTPD_STACK    8192
#define FORM_BUF_MAX   4096
#define PORTAL_MAX_NAME 63    /* dns qname labels */

static bool s_active = false;
static bool s_ap_netif_created = false;
static httpd_handle_t s_httpd = NULL;
static TaskHandle_t s_dns_task = NULL;
static char s_ssid[32];
static char s_info[192];

/* ------------------------------------------------------------------ */
/* Page                                                                 */
/* ------------------------------------------------------------------ */

static const char PAGE_HEAD[] =
    "<!DOCTYPE html><html lang=\"zh\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>ESP32-Postman 配网</title>"
    "<style>body{font-family:system-ui,sans-serif;max-width:480px;margin:24px auto;"
    "padding:0 12px;color:#222}fieldset{border:1px solid #ccc;border-radius:8px;"
    "margin:12px 0}legend{font-weight:600}label{display:block;margin:10px 0 2px}"
    "input[type=text],input[type=password],input[type=url]{width:100%%;"
    "box-sizing:border-box;padding:8px;border:1px solid #aaa;border-radius:6px}"
    "input[type=submit]{width:100%%;padding:10px;background:#0a7d33;color:#fff;"
    "border:0;border-radius:6px;font-size:16px;margin-top:12px}"
    ".hint{color:#777;font-size:12px}.dev{background:#f3f6fa;border-radius:8px;"
    "padding:8px 12px;font-size:13px;margin:12px 0}</style></head><body>"
    "<h2 style=\"margin-bottom:4px\">ESP32-Postman 配网</h2>"
    "<div class=\"dev\">设备：%s<br>固件：%s</div>"
    "<form action=\"/save\" method=\"post\" accept-charset=\"utf-8\">"
    "<fieldset><legend>WiFi 网络</legend>"
    "<label>WiFi 名称 (SSID)</label>"
    "<input type=\"text\" name=\"ssid\" maxlength=\"32\" required>"
    "<label>WiFi 密码</label>"
    "<input type=\"password\" name=\"psk\" maxlength=\"63\">"
    "<div class=\"hint\">开放网络可留空</div></fieldset>"
    "<fieldset><legend>服务器 (envelope)</legend>"
    "<label>WebSocket URL（ws:// 或 wss://）</label>"
    "<input type=\"url\" name=\"ws_url\" maxlength=\"511\" required "
    "placeholder=\"ws://192.168.1.10:9000/\">"
    "<label>鉴权 Token（可选，随握手头发送）</label>"
    "<input type=\"text\" name=\"token\" maxlength=\"127\">"
    "<label><input type=\"checkbox\" name=\"tls_skip\" checked> "
    "跳过 TLS 证书校验（内网/自签）</label></fieldset>"
    "<input type=\"submit\" value=\"保存并重启\">"
    "</form><p class=\"hint\">保存后设备将自动重启并连接服务器。"
    "WiFi 无法连接时本页面也会自动出现（约 45 秒），"
    "运行中长按 BOOT 键 5 秒也可进入本页面。</p>"
    "</body></html>";

static const char PAGE_OK[] =
    "<!DOCTYPE html><html lang=\"zh\"><head><meta charset=\"utf-8\">"
    "<meta http-equiv=\"refresh\" content=\"3;url=/\">"
    "<title>已保存</title></head><body style=\"font-family:sans-serif;"
    "max-width:480px;margin:40px auto;padding:0 12px\">"
    "<h2>配置已保存</h2><p>设备即将重启并连接服务器，请稍候…</p>"
    "<p class=\"hint\">如仍无法连接，请重新进入本页检查 WiFi/地址。</p>"
    "</body></html>";

/* ------------------------------------------------------------------ */
/* form helpers                                                        */
/* ------------------------------------------------------------------ */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* url-decode one value (max max_len incl. NUL). Returns decoded length. */
static int url_decode(const char *src, int src_len, char *dst, int max_len)
{
    int n = 0;
    for (int i = 0; i < src_len && n < max_len - 1; i++) {
        if (src[i] == '+') {
            dst[n++] = ' ';
        } else if (src[i] == '%' && i + 2 < src_len
                   && hex_val(src[i + 1]) >= 0 && hex_val(src[i + 2]) >= 0) {
            dst[n++] = (char)(hex_val(src[i + 1]) * 16 + hex_val(src[i + 2]));
            i += 2;
        } else {
            dst[n++] = src[i];
        }
    }
    dst[n] = '\0';
    return n;
}

typedef struct {
    char ssid[CFG_MAX_SSID_LEN];
    char psk[CFG_MAX_PSK_LEN];
    char ws_url[CFG_MAX_URL_LEN];
    char token[CFG_MAX_TOKEN_LEN];
    bool tls_skip;
} prov_form_t;

/* Parse an application/x-www-form-urlencoded body. Unknown fields ignored. */
static void parse_form(const char *body, int len, prov_form_t *f)
{
    memset(f, 0, sizeof(*f));
    int i = 0;
    char key[64];
    char val[CFG_MAX_URL_LEN + 1];
    while (i < len) {
        int j = i;
        while (j < len && body[j] != '=' && body[j] != '&') {
            j++;
        }
        int klen = (body[j] == '=') ? j - i : 0;
        if (klen == 0 || klen >= (int)sizeof(key)) {
            while (j < len && body[j] != '&') {
                j++;
            }
            i = (j < len) ? j + 1 : len;
            continue;
        }
        url_decode(body + i, klen, key, sizeof(key));
        int vstart = (body[j] == '=') ? j + 1 : j;
        int vend = vstart;
        while (vend < len && body[vend] != '&') {
            vend++;
        }
        if (vstart <= vend) {
            url_decode(body + vstart, vend - vstart, val, sizeof(val));
        } else {
            val[0] = '\0';
        }
        if (strcmp(key, "ssid") == 0) {
            strlcpy(f->ssid, val, sizeof(f->ssid));
        } else if (strcmp(key, "psk") == 0) {
            strlcpy(f->psk, val, sizeof(f->psk));
        } else if (strcmp(key, "ws_url") == 0) {
            strlcpy(f->ws_url, val, sizeof(f->ws_url));
        } else if (strcmp(key, "token") == 0) {
            strlcpy(f->token, val, sizeof(f->token));
        } else if (strcmp(key, "tls_skip") == 0) {
            f->tls_skip = true;
        }
        i = (vend < len) ? vend + 1 : len;
    }
}

/* ------------------------------------------------------------------ */
/* HTTP handlers                                                       */
/* ------------------------------------------------------------------ */

static void send_page(httpd_req_t *req)
{
    httpd_resp_set_status(req, "200 OK");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    size_t need = strlen(PAGE_HEAD) + 2 * sizeof(s_info) + 64;
    char *head = malloc(need);
    if (!head) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return;
    }
    snprintf(head, need, PAGE_HEAD, s_info, FW_VERSION);
    httpd_resp_send_chunk(req, head, HTTPD_RESP_USE_STRLEN);
    httpd_resp_send_chunk(req, NULL, 0);
    free(head);
}

static esp_err_t handle_save(httpd_req_t *req)
{
    char *body = malloc(FORM_BUF_MAX);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    int total = 0;
    int got = 0;
    while (total < FORM_BUF_MAX - 1
           && (got = httpd_req_recv(req, body + total, FORM_BUF_MAX - 1 - total)) > 0) {
        total += got;
    }
    body[total] = '\0';
    if (got < 0) {
        LOGW("save: body read failed");
        free(body);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "read failed");
        return ESP_FAIL;
    }
    LOGI("save: received %d bytes of form data", total);

    prov_form_t f;
    parse_form(body, total, &f);
    free(body);

    /* validate */
    if (f.ssid[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ssid required");
        return ESP_FAIL;
    }
    if (strncmp(f.ws_url, "ws://", 5) != 0
        && strncmp(f.ws_url, "wss://", 6) != 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "ws_url must start with ws:// or wss://");
        return ESP_FAIL;
    }
    if (strlen(f.ssid) >= sizeof(f.ssid)
        || strlen(f.psk) >= sizeof(f.psk)
        || strlen(f.ws_url) >= sizeof(f.ws_url)
        || strlen(f.token) >= sizeof(f.token)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "field too long");
        return ESP_FAIL;
    }

    esp_err_t err = storage_set_str(NVS_NS_CFG, NVS_KEY_WIFI_SSID, f.ssid);
    if (err == ESP_OK) {
        err = storage_set_str(NVS_NS_CFG, NVS_KEY_WIFI_PSK, f.psk);
    }
    if (err == ESP_OK) {
        err = storage_set_str(NVS_NS_CFG, NVS_KEY_WS_URL, f.ws_url);
    }
    if (err == ESP_OK) {
        err = storage_set_str(NVS_NS_CFG, NVS_KEY_WS_TOKEN, f.token);
    }
    if (err == ESP_OK) {
        err = storage_set_i32(NVS_NS_CFG, NVS_KEY_TLS_SKIP, f.tls_skip ? 1 : 0);
    }
    if (err != ESP_OK) {
        LOGE("save to NVS failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "nvs write failed");
        return ESP_FAIL;
    }
    LOGI("config saved: ssid=%s ws_url=%s tls_skip=%d - rebooting",
         f.ssid, f.ws_url, (int)f.tls_skip);

    httpd_resp_set_status(req, "200 OK");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send_chunk(req, PAGE_OK, HTTPD_RESP_USE_STRLEN);
    httpd_resp_send_chunk(req, NULL, 0);

    vTaskDelay(pdMS_TO_TICKS(400));
    esp_restart();
    return ESP_OK;  /* not reached */
}

static esp_err_t root_handler(httpd_req_t *req)
{
    if (req->method == HTTP_POST && strcmp(req->uri, "/save") == 0) {
        return handle_save(req);
    }
    send_page(req);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Captive portal DNS (answers every A query with 192.168.4.1)         */
/* ------------------------------------------------------------------ */

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xff);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xff);
    p[2] = (uint8_t)((v >> 8) & 0xff);
    p[3] = (uint8_t)(v & 0xff);
}

static void dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        LOGE("dns: socket failed");
        vTaskDelete(NULL);
        return;
    }
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(53);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        LOGE("dns: bind :53 failed");
        closesocket(sock);
        vTaskDelete(NULL);
        return;
    }
    LOGI("dns captive portal ready on :53 -> 192.168.4.1");

    uint8_t buf[512];
    uint8_t reply[512];
    for (;;) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(sock, buf, sizeof(buf), 0,
                         (struct sockaddr *)&from, &from_len);
        if (n < 12) {
            continue;
        }
        uint16_t qd = (uint16_t)((buf[4] << 8) | buf[5]);
        if (qd == 0) {
            continue;
        }
        /* skip qname (labels) */
        int p = 12;
        while (p < n && buf[p] != 0) {
            p += buf[p] + 1;
        }
        if (p >= n) {
            continue;
        }
        p++;  /* root label */
        if (p + 4 > n) {
            continue;
        }
        uint16_t qtype = (uint16_t)((buf[p] << 8) | buf[p + 1]);
        int qend = p + 4;   /* type + class */

        memcpy(reply, buf, 2);            /* id */
        put16(reply + 2, 0x8180);         /* QR|RD|RA */
        put16(reply + 4, 1);              /* qd */
        int rlen = 6;

        if (qtype == 1) {   /* A: answer with the portal IP */
            put16(reply + 6, 1);          /* an */
            put16(reply + 8, 0);
            put16(reply + 10, 0);
            rlen = 12;
            memcpy(reply + rlen, buf + 12, (size_t)(qend - 12)); /* question */
            rlen += qend - 12;
            reply[rlen++] = 0xC0;         /* name pointer to qname */
            reply[rlen++] = 0x0C;
            put16(reply + rlen, 1);       /* A */
            put16(reply + rlen + 2, 1);   /* IN */
            put32(reply + rlen + 4, 60);  /* ttl */
            put16(reply + rlen + 8, 4);   /* rdlen */
            rlen += 10;
            reply[rlen++] = 192;
            reply[rlen++] = 168;
            reply[rlen++] = 4;
            reply[rlen++] = 1;
        } else {            /* other types: empty answer, no error */
            put16(reply + 6, 0);
            put16(reply + 8, 0);
            put16(reply + 10, 0);
            rlen = 12;
            memcpy(reply + rlen, buf + 12, (size_t)(qend - 12));
            rlen += qend - 12;
        }
        sendto(sock, reply, (size_t)rlen, 0, (struct sockaddr *)&from, from_len);
    }
}

/* ------------------------------------------------------------------ */
/* softAP + portal bring-up                                            */
/* ------------------------------------------------------------------ */

/* Catch every URI (captive portal: phones probe /generate_204 etc).
 * IDF v6's default uri matcher does not treat "*" as match-all, so we
 * install our own matcher and dispatch by path inside root_handler. */
static bool uri_match_any(const char *ref_uri, const char *req_uri,
                          size_t match_upto)
{
    (void)ref_uri;
    (void)req_uri;
    (void)match_upto;
    return true;
}

static esp_err_t net_init_once(void)
{
    esp_netif_init();
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        LOGE("event loop create failed: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

static esp_err_t wifi_init_if_needed(void)
{
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&wc);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        LOGE("esp_wifi_init failed: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

static void make_ap_ssid(char *out, size_t len)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out, len, "ESP-Postman-%02x%02x%02x", mac[3], mac[4], mac[5]);
}

static esp_err_t ap_start(void)
{
    if (!s_ap_netif_created) {
        esp_netif_create_default_wifi_ap();
        s_ap_netif_created = true;
    }

    make_ap_ssid(s_ssid, sizeof(s_ssid));
    const char *psk = CFG_DEFAULT_AP_PSK;
    if (psk[0] != '\0' && strlen(psk) < 8) {
        LOGW("PM_PROV_AP_PSK too short (<8), using open AP");
        psk = "";
    }

    wifi_config_t ap = {0};
    snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "%s", s_ssid);
    if (psk[0] != '\0') {
        snprintf((char *)ap.ap.password, sizeof(ap.ap.password), "%s", psk);
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        ap.ap.authmode = WIFI_AUTH_OPEN;
    }
    ap.ap.max_connection = 4;

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    }
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        LOGE("AP start failed: %s", esp_err_to_name(err));
        return err;
    }
    LOGI("softAP '%s' up (%s)", s_ssid,
         psk[0] ? "WPA2-PSK" : "open");
    return ESP_OK;
}

static esp_err_t portal_start(void)
{
    /* DNS responder */
    if (!s_dns_task) {
        if (xTaskCreate(dns_task, "prov_dns", DNS_TASK_STACK, NULL,
                        DNS_TASK_PRIO, &s_dns_task) != pdPASS) {
            LOGE("dns task create failed");
        }
    }

    if (s_httpd) {
        return ESP_OK;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = HTTPD_STACK;
    cfg.max_uri_handlers = 8;
    cfg.max_open_sockets = 4;
    cfg.uri_match_fn = uri_match_any;
    esp_err_t err = httpd_start(&s_httpd, &cfg);
    if (err != ESP_OK) {
        LOGE("httpd start failed: %s", esp_err_to_name(err));
        return err;
    }
    httpd_uri_t root = {
        .uri = "*",           /* catch every path (captive portal) */
        .method = HTTP_ANY,   /* httpd_method_t is a plain enum, not a bitmask */
        .handler = root_handler,
        .user_ctx = NULL,
    };
    err = httpd_register_uri_handler(s_httpd, &root);
    if (err != ESP_OK) {
        LOGE("httpd register failed: %s", esp_err_to_name(err));
        return err;
    }
    if (err != ESP_OK) {
        LOGE("httpd register failed: %s", esp_err_to_name(err));
        return err;
    }
    LOGI("config portal ready on http://192.168.4.1/");
    return ESP_OK;
}

static esp_err_t prov_start_common(void)
{
    esp_err_t err = net_init_once();
    if (err != ESP_OK) {
        return err;
    }
    err = wifi_init_if_needed();
    if (err != ESP_OK) {
        return err;
    }
    err = ap_start();
    if (err != ESP_OK) {
        return err;
    }
    return portal_start();
}

/* info line: "esp32-xxxxxx (MAC 68:..) - ip" shown on the page */
static void make_info(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char dev_id[CFG_MAX_ID_LEN];
    esp_err_t err = storage_get_str(NVS_NS_CFG, NVS_KEY_DEVICE_ID,
                                    dev_id, sizeof(dev_id));
    if (err != ESP_OK) {
        snprintf(dev_id, sizeof(dev_id), "esp32-%02x%02x%02x",
                 mac[3], mac[4], mac[5]);
    }
    snprintf(s_info, sizeof(s_info),
             "%s（MAC %02x:%02x:%02x:%02x:%02x:%02x）",
             dev_id, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

esp_err_t prov_web_start_boot(void)
{
    if (s_active) {
        return ESP_OK;
    }
    make_info();
    esp_err_t err = prov_start_common();
    if (err == ESP_OK) {
        s_active = true;
        LOGI("provisioning mode active (boot entry)");
    }
    return err;
}

esp_err_t prov_web_start_after_sta(void)
{
    if (s_active) {
        return ESP_OK;
    }
    make_info();
    esp_err_t err = prov_start_common();   /* esp_wifi_init already done: no-op */
    if (err == ESP_OK) {
        s_active = true;
        LOGI("provisioning mode active (runtime entry)");
    }
    return err;
}

bool prov_web_active(void)
{
    return s_active;
}

#endif /* CONFIG_PM_EXTRAS_ENABLE */
