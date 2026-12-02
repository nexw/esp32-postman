/*
 * main.c - ESP32-Postman (WS v3) entry point
 *
 * Boot flow:
 *   NVS config -> WiFi STA (wait IP) -> [extras: NTP] -> WS connect
 *     -> hello on CONNECTED -> periodic hb -> execute type:"task" frames
 *
 * Core build keeps only 连/跑/报. AP provisioning, LED, NTP and GPIO
 * events live in extras/ behind CONFIG_PM_EXTRAS_ENABLE.
 *
 * app_main is declared WEAK: the Unity test build can override it.
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "cJSON.h"

#include "logging.h"
#include "config.h"
#include "storage.h"
#include "wifi_mgr.h"
#include "ws_link.h"
#include "http_exec.h"

#if CONFIG_PM_EXTRAS_ENABLE
#include "driver/gpio.h"
#include "health_led.h"
#include "ntp_sync.h"
#include "gpio_evt.h"
#include "prov_web.h"
#define LED_INIT()            health_led_init()
#define LED_SET(state)        health_led_set_state(state)
#else
#define LED_INIT()            ((void)0)
#define LED_SET(state)        ((void)0)
#endif

LOG_TAG_DEF("main");

#define HB_TASK_STACK   4096
#define HB_TASK_PRIO    4
#define HB_INTERVAL_MS  30000

static postman_config_t s_cfg;
static ws_link_t *s_ws = NULL;

/* ------------------------------------------------------------------ */
/* JSON payload helpers                                                */
/* ------------------------------------------------------------------ */

/* Serialize + send one message object; always consumes the cJSON root. */
static esp_err_t send_json(cJSON *root)
{
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt) {
        LOGE("cJSON_Print failed");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ws_link_send_text(s_ws, txt, (int)strlen(txt));
    if (err != ESP_OK) {
        LOGW("ws send failed (%s): %.100s", esp_err_to_name(err), txt);
    }
    free(txt);
    return err;
}

/* hello: sent right after every WS (re)connect so the server can register
 * the device before pushing tasks. */
static void send_hello(void)
{
    cJSON *r = cJSON_CreateObject();
    if (!r) {
        return;
    }
    cJSON_AddNumberToObject(r, "v", 3);
    cJSON_AddStringToObject(r, "type", "hello");
    cJSON_AddStringToObject(r, "device_id", s_cfg.device_id);
    cJSON_AddStringToObject(r, "fw", FW_VERSION);
    cJSON_AddStringToObject(r, "ip", wifi_mgr_ip_str());
    LOGI("sending hello (device_id=%s)", s_cfg.device_id);
    send_json(r);
}

/* heartbeat: liveness + minimal diagnostics for the Node-RED registry. */
static esp_err_t send_heartbeat(void)
{
    cJSON *r = cJSON_CreateObject();
    if (!r) {
        return ESP_ERR_NO_MEM;
    }
    int8_t rssi = 0;
    if (wifi_mgr_get_rssi(&rssi) != ESP_OK) {
        rssi = 0;
    }
    cJSON_AddNumberToObject(r, "v", 3);
    cJSON_AddStringToObject(r, "type", "hb");
    cJSON_AddStringToObject(r, "device_id", s_cfg.device_id);
    cJSON_AddNumberToObject(r, "rssi", rssi);
    cJSON_AddNumberToObject(r, "heap_free",
                            (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(r, "uptime_s",
                            (double)(esp_timer_get_time() / 1000000ULL));
    return send_json(r);
}

/* http_result failure frame (status:0 + error), sent from the rx context
 * for tasks we cannot execute right now (busy). */
static void send_fail(const char *id, const char *error)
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
    send_json(r);
}

/* ------------------------------------------------------------------ */
/* Inbound frames (v3: only type:"task" is executable)                 */
/* ------------------------------------------------------------------ */

static void handle_rx(const char *payload, int len)
{
    cJSON *root = cJSON_ParseWithLength(payload, (size_t)len);
    if (!root) {
        LOGW("rx: invalid JSON (len=%d), prefix: %.80s", len, payload);
        return;
    }
    const char *type = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(root, "type"));
    const char *id = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(root, "id"));

    if (!type || strcmp(type, "task") != 0) {
        LOGD("rx frame len=%d type=%s (ignored)", len,
             type ? type : "-");
        cJSON_Delete(root);
        return;
    }
    if (!id || id[0] == '\0') {
        LOGW("rx task without id (len=%d), dropping", len);
        cJSON_Delete(root);
        return;
    }

    esp_err_t err = http_exec_submit(root);
    if (err == ESP_OK) {
        LOGD("http task queued (id=%s)", id);
        return;                      /* executor owns root now */
    }
    if (err == ESP_ERR_INVALID_STATE) {
        LOGW("executor busy, replying busy (id=%s)", id);
        send_fail(id, "busy");
    } else {
        LOGW("executor submit failed: %s", esp_err_to_name(err));
        send_fail(id, "internal");
    }
    cJSON_Delete(root);
}

static void on_ws_evt(ws_link_evt_t evt, const char *payload, int len,
                      void *ctx)
{
    (void)ctx;
    switch (evt) {
    case WS_EVT_CONNECTED:
        LOGI("WS link up");
        LED_SET(PM_LED_WS_READY);
        send_hello();
        break;
    case WS_EVT_DISCONNECTED:
        LED_SET(PM_LED_WS_CONNECT);
        break;
    case WS_EVT_RX_TEXT:
        handle_rx(payload, len);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Heartbeat task                                                      */
/* ------------------------------------------------------------------ */

static void hb_task(void *arg)
{
    (void)arg;
    LOGI("heartbeat task started (every %d s)", HB_INTERVAL_MS / 1000);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(HB_INTERVAL_MS));
        if (s_ws && ws_link_connected(s_ws)) {
            esp_err_t err = send_heartbeat();
            if (err == ESP_OK) {
                LOGI("heartbeat sent (rssi/heap/uptime)");
            }
        }
    }
}

/* Sender used by the http executor (runs on the executor task). */
static esp_err_t ws_sender(const char *json, int len, void *ctx)
{
    ws_link_t *l = ctx;
    return l ? ws_link_send_text(l, json, len) : ESP_ERR_INVALID_STATE;
}

/* ------------------------------------------------------------------ */
/* AP provisioning entry points (extras only)                          */
/* ------------------------------------------------------------------ */

#if CONFIG_PM_EXTRAS_ENABLE

/* Runtime switch (STA running): stop WS/WiFi and bring up the portal.
 * Saving the page reboots the device; until then we stay in AP mode. */
static void enter_prov_mode(const char *why)
{
    if (prov_web_active()) {
        return;
    }
    LOGW("== entering AP provisioning mode: %s ==", why);
    LED_SET(PM_LED_AP_CFG);
    if (s_ws) {
        ws_link_destroy(s_ws);
        s_ws = NULL;
    }
    wifi_mgr_stop();
    esp_err_t err = prov_web_start_after_sta();
    if (err != ESP_OK) {
        LOGE("prov_web_start_after_sta failed: %s", esp_err_to_name(err));
    }
}

/* Boot entry: configuration missing / incomplete -> straight to AP. */
static void run_prov_boot(void)
{
    LOGW("== booting into AP provisioning mode (config incomplete) ==");
    LED_SET(PM_LED_AP_CFG);
    esp_err_t err = prov_web_start_boot();
    if (err != ESP_OK) {
        LOGE("prov_web_start_boot failed: %s", esp_err_to_name(err));
    }
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(60000));
    }
}

/* BOOT button monitor: long press (PM_PROV_BTN_HOLD_MS) enters AP mode. */
static void btn_task(void *arg)
{
    (void)arg;
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << CFG_PROV_BTN_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        LOGW("gpio_config(BOOT) failed: %s", esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }
    bool down = false;
    uint32_t hold_ms = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));
        bool now_down = (gpio_get_level((gpio_num_t)CFG_PROV_BTN_GPIO) == 0);
        if (now_down && !down) {
            hold_ms = 0;              /* fresh press */
        } else if (now_down) {
            hold_ms += 50;
        } else if (down && hold_ms >= CFG_PROV_BTN_HOLD_MS) {
            LOGI("BOOT long press (%u ms) detected", hold_ms);
            enter_prov_mode("BOOT button long press");
        } else {
            hold_ms = 0;
        }
        down = now_down;
    }
}

#else /* !CONFIG_PM_EXTRAS_ENABLE */

static void enter_prov_mode(const char *why)
{
    LOGE("extras disabled: cannot enter AP provisioning (%s)", why);
}

static void run_prov_boot(void)
{
    LOGE("config incomplete: provision Wi-Fi/WS via scripts/provision_nvs.py");
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(60000));
    }
}

#endif /* CONFIG_PM_EXTRAS_ENABLE */

static void wait_wifi_or_prov(void)
{
    int fails = 0;
    if (!wifi_mgr_is_connected()) {
        LED_SET(PM_LED_WIFI_WAIT);
    }
    for (;;) {
        if (wifi_mgr_wait_connected(15000) == ESP_OK) {
            LOGI("WiFi ready, IP=%s", wifi_mgr_ip_str());
            LED_SET(PM_LED_WS_CONNECT);
            return;
        }
        fails++;
        LOGW("no IP after 15 s (attempt %d), retrying...", fails);
        LED_SET(PM_LED_WIFI_WAIT);
#if CONFIG_PM_EXTRAS_ENABLE
        if (fails >= CFG_PROV_STA_FAILS) {
            enter_prov_mode("STA connect failed");
            for (;;) {
                vTaskDelay(pdMS_TO_TICKS(60000));   /* wait for save/reboot */
            }
        }
#else
        if (fails >= 3) {
            LOGW("check credentials; no AP fallback in the core build");
            fails = 0;
        }
#endif
    }
}

/* ------------------------------------------------------------------ */

__attribute__((weak)) void app_main(void)
{
    /* 1. NVS + config */
    esp_err_t err = storage_init();
    if (err != ESP_OK) {
        LOGE("storage init failed: %s", esp_err_to_name(err));
    }
    storage_load_config(&s_cfg);

    LOGI("================ ESP32-Postman WS boot (reset=%d) ================",
         (int)esp_reset_reason());
    LOGI("Firmware: %s (IDF %s)", FW_VERSION, IDF_VER);

    /* 2. Optional status LED */
    LED_INIT();
    LED_SET(PM_LED_BOOT);
    vTaskDelay(pdMS_TO_TICKS(400));

    /* 2.5 HTTP executor (single flight; accepts tasks once WS is up) */
    err = http_exec_init(s_cfg.tls_skip_verify);
    if (err != ESP_OK) {
        LOGE("http_exec_init failed: %s", esp_err_to_name(err));
    }

#if CONFIG_PM_EXTRAS_ENABLE
    /* 2.6 BOOT button (long press -> AP provisioning) */
    xTaskCreate(btn_task, "btn", 3072, NULL, 4, NULL);
#endif

    /* 3. Decide: provisioning or normal STA operation */
    if (s_cfg.wifi_ssid[0] == '\0' || s_cfg.ws_url[0] == '\0') {
        LOGW("config incomplete (ssid=%s ws_url=%s)",
             s_cfg.wifi_ssid[0] ? "set" : "EMPTY",
             s_cfg.ws_url[0] ? "set" : "EMPTY");
        run_prov_boot();   /* loops forever; reboot happens after saving */
    }

    err = wifi_mgr_start(s_cfg.wifi_ssid, s_cfg.wifi_psk);
    if (err != ESP_OK) {
        LOGE("wifi_mgr_start failed: %s", esp_err_to_name(err));
        run_prov_boot();
    }
    wait_wifi_or_prov();

#if CONFIG_PM_EXTRAS_ENABLE
    /* 4. NTP (optional): only useful for TLS certificate time checks. */
    if (CONFIG_PM_NTP_ENABLE) {
        ntp_sync_start();
        if (!ntp_sync_wait(4000)) {
            LOGW("NTP not synced yet; continuing (SNTP still syncing)");
        }
    }
#endif

    /* 5. WS link */
    s_ws = ws_link_create(s_cfg.ws_url,
                          s_cfg.ws_token[0] ? s_cfg.ws_token : NULL,
                          s_cfg.tls_skip_verify);
    if (!s_ws) {
        LOGE("ws_link_create failed for '%s'", s_cfg.ws_url);
        enter_prov_mode("invalid WS URL");
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(60000));
        }
    }
    ws_link_set_cb(s_ws, on_ws_evt, NULL);
    err = ws_link_start(s_ws);
    if (err != ESP_OK) {
        LOGE("ws_link_start failed: %s", esp_err_to_name(err));
        enter_prov_mode("WS link start failed");
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(60000));
        }
    }
    http_exec_set_sender(ws_sender, s_ws);

    /* 6. Heartbeat */
    xTaskCreate(hb_task, "hb", HB_TASK_STACK, NULL, HB_TASK_PRIO, NULL);

    /* 6.5 GPIO switch event input (extras): level changes as gpio frames. */
#if CONFIG_PM_EXTRAS_ENABLE
    if (s_cfg.gpio_evt_enable && s_cfg.gpio_pin_count > 0) {
        gpio_evt_cfg_t g = {
            .pins = s_cfg.gpio_pins,
            .pin_count = s_cfg.gpio_pin_count,
            .debounce_ms = s_cfg.gpio_debounce_ms,
            .coalesce_ms = s_cfg.gpio_coalesce_ms,
        };
        err = gpio_evt_start(&g, ws_sender, s_ws);
        if (err != ESP_OK) {
            LOGE("gpio_evt_start failed: %s", esp_err_to_name(err));
        }
    } else {
        LOGI("gpio event input disabled");
    }
#else
    LOGI("extras disabled: no gpio event input");
#endif

    /* main task idles; everything else is event/task driven */
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(60000));
    }
}
