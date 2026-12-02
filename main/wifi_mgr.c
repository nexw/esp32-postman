/*
 * wifi_mgr.c - STA WiFi connection manager with auto-reconnect
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"

#include "logging.h"
#include "wifi_mgr.h"

LOG_TAG_DEF("wifi_mgr");

#define WIFI_EVT_GOT_IP       BIT0
#define WIFI_EVT_DISCONNECTED BIT1

#define RECONNECT_MIN_MS  2000
#define RECONNECT_MAX_MS  30000

static EventGroupHandle_t s_evt;
static char s_ip[16] = {0};
static bool s_started = false;

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        LOGI("STA started, connecting...");
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev = data;
        LOGW("STA disconnected (reason=%d), reconnecting...", ev ? ev->reason : -1);
        xEventGroupClearBits(s_evt, WIFI_EVT_GOT_IP);
        xEventGroupSetBits(s_evt, WIFI_EVT_DISCONNECTED);
        /* throttle reconnects from the wifi task context */
        static uint32_t last_attempt = 0;
        uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
        uint32_t delay = RECONNECT_MIN_MS;
        if (last_attempt != 0 && (now - last_attempt) < RECONNECT_MAX_MS) {
            delay = RECONNECT_MAX_MS - (now - last_attempt);
        }
        if (delay > RECONNECT_MIN_MS) {
            vTaskDelay(pdMS_TO_TICKS(delay));
        }
        last_attempt = xTaskGetTickCount() * portTICK_PERIOD_MS;
        esp_wifi_connect();
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        LOGI("Got IP: %s", s_ip);
        xEventGroupClearBits(s_evt, WIFI_EVT_DISCONNECTED);
        xEventGroupSetBits(s_evt, WIFI_EVT_GOT_IP);
    }
}

esp_err_t wifi_mgr_start(const char *ssid, const char *psk)
{
    if (s_started) {
        return ESP_OK;
    }
    if (!ssid || ssid[0] == '\0') {
        LOGE("wifi_mgr_start: empty ssid (provisioning page is an M4 feature)");
        return ESP_ERR_INVALID_ARG;
    }

    s_evt = xEventGroupCreate();
    if (!s_evt) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &on_ip_event, NULL, NULL));

    wifi_config_t wc = {0};
    snprintf((char *)wc.sta.ssid, sizeof(wc.sta.ssid), "%s", ssid);
    snprintf((char *)wc.sta.password, sizeof(wc.sta.password), "%s",
             psk ? psk : "");
    wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());

    s_started = true;
    LOGI("WiFi start requested (SSID=%s)", ssid);
    return ESP_OK;
}

bool wifi_mgr_is_connected(void)
{
    return s_started && (xEventGroupGetBits(s_evt) & WIFI_EVT_GOT_IP) != 0;
}

esp_err_t wifi_mgr_wait_connected(int timeout_ms)
{
    EventBits_t bits = xEventGroupWaitBits(s_evt, WIFI_EVT_GOT_IP,
                                           pdFALSE, pdTRUE, pdMS_TO_TICKS(timeout_ms));
    return (bits & WIFI_EVT_GOT_IP) ? ESP_OK : ESP_ERR_TIMEOUT;
}

const char *wifi_mgr_ip_str(void)
{
    return s_ip;
}

esp_err_t wifi_mgr_stop(void)
{
    if (!s_started) {
        return ESP_OK;
    }
    esp_err_t err = esp_wifi_stop();
    s_started = false;
    s_ip[0] = '\0';
    if (s_evt) {
        xEventGroupClearBits(s_evt, WIFI_EVT_GOT_IP | WIFI_EVT_DISCONNECTED);
    }
    LOGI("WiFi STA stopped");
    return err;
}

esp_err_t wifi_mgr_get_rssi(int8_t *rssi_out)
{
    if (!s_started || !rssi_out) {
        return ESP_ERR_INVALID_STATE;
    }
    wifi_ap_record_t ap = {0};
    esp_err_t err = esp_wifi_sta_get_ap_info(&ap);
    if (err != ESP_OK) {
        return err;
    }
    *rssi_out = ap.rssi;
    return ESP_OK;
}
