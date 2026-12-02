/*
 * storage.c - NVS wrapper (runtime config + diagnostics)
 *
 * Config resolution: NVS (cfg namespace) wins over Kconfig defaults.
 * scripts/provision_nvs.py and the optional AP portal write the same keys.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_system.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"

#include "logging.h"
#include "storage.h"

LOG_TAG_DEF("storage");

/* ------------------------------------------------------------------ */
/* NVS low-level helpers                                               */
/* ------------------------------------------------------------------ */

esp_err_t storage_get_str(const char *ns, const char *key, char *out, size_t len)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(ns, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_get_str(h, key, out, &len);
    nvs_close(h);
    return err;
}

esp_err_t storage_set_str(const char *ns, const char *key, const char *val)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, key, val);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t storage_get_i32(const char *ns, const char *key, int32_t *out)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(ns, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_get_i32(h, key, out);
    nvs_close(h);
    return err;
}

esp_err_t storage_set_i32(const char *ns, const char *key, int32_t val)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_i32(h, key, val);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/* ------------------------------------------------------------------ */
/* Init                                                                */
/* ------------------------------------------------------------------ */

esp_err_t storage_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        LOGE("nvs_flash_init failed: %s", esp_err_to_name(err));
    }
    return err;
}

/* ------------------------------------------------------------------ */
/* Config                                                              */
/* ------------------------------------------------------------------ */

static void gen_device_id(char *out, size_t len)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    /* last 3 bytes = 6 hex digits, e.g. aa:bb:cc:dd:ee:ff -> esp32-abc123 */
    snprintf(out, len, "esp32-%02x%02x%02x", mac[3], mac[4], mac[5]);
}

/* NVS key -> cfg field with Kconfig default. */
static void load_str(const char *key, char *out, size_t size, const char *dflt)
{
    esp_err_t err = storage_get_str(NVS_NS_CFG, key, out, size);
    if (err != ESP_OK) {
        snprintf(out, size, "%s", dflt ? dflt : "");
    }
}

/* Parse "4,5,6,7" into an int array (<= max entries, pins 0..48). */
#if CONFIG_PM_EXTRAS_ENABLE
static int parse_pin_list(const char *s, int *out, int max)
{
    int n = 0;
    const char *p = s;
    while (p && *p && n < max) {
        while (*p == ',' || *p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p) {
            break;
        }
        char *end = NULL;
        long v = strtol(p, &end, 10);
        if (end == p) {
            break;
        }
        if (v >= 0 && v <= 48) {
            out[n++] = (int)v;
        }
        p = end;
    }
    return n;
}
#endif

/* NVS bool key -> cfg bool with compile-time default. */
static bool load_bool(const char *key, bool dflt)
{
    int32_t v = -1;
    if (storage_get_i32(NVS_NS_CFG, key, &v) == ESP_OK) {
        return v != 0;
    }
    return dflt;
}

void storage_load_config(postman_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));

    load_str(NVS_KEY_WIFI_SSID, cfg->wifi_ssid, sizeof(cfg->wifi_ssid),
             CFG_DEFAULT_WIFI_SSID);
    load_str(NVS_KEY_WIFI_PSK,  cfg->wifi_psk,  sizeof(cfg->wifi_psk),
             CFG_DEFAULT_WIFI_PSK);
    load_str(NVS_KEY_WS_URL,    cfg->ws_url,    sizeof(cfg->ws_url),
             CFG_DEFAULT_WS_URL);
    load_str(NVS_KEY_WS_TOKEN,  cfg->ws_token,  sizeof(cfg->ws_token),
             CFG_DEFAULT_WS_TOKEN);

    cfg->tls_skip_verify = load_bool(NVS_KEY_TLS_SKIP, CFG_DEFAULT_TLS_SKIP);

    /* device_id: NVS override or MAC-derived */
    esp_err_t err = storage_get_str(NVS_NS_CFG, NVS_KEY_DEVICE_ID,
                                    cfg->device_id, sizeof(cfg->device_id));
    if (err != ESP_OK) {
        gen_device_id(cfg->device_id, sizeof(cfg->device_id));
    }

#if CONFIG_PM_EXTRAS_ENABLE
    /* GPIO switch event input: pins "4,5,6,7" + timings. */
    int32_t v = 0;
    cfg->gpio_evt_enable = CFG_DEFAULT_GPIO_EVT_ON;
    char pins[64];
    load_str(NVS_KEY_GPIO_SW, pins, sizeof(pins), CFG_DEFAULT_GPIO_PINS);
    cfg->gpio_pin_count = parse_pin_list(pins, cfg->gpio_pins, CFG_GPIO_SW_MAX);
    cfg->gpio_debounce_ms = CFG_DEFAULT_GPIO_DB_MS;
    if (storage_get_i32(NVS_NS_CFG, NVS_KEY_GPIO_DB, &v) == ESP_OK
        && v >= 5 && v <= 500) {
        cfg->gpio_debounce_ms = (int)v;
    }
    cfg->gpio_coalesce_ms = CFG_DEFAULT_GPIO_CO_MS;
    if (storage_get_i32(NVS_NS_CFG, NVS_KEY_GPIO_CO, &v) == ESP_OK
        && v >= 10 && v <= 2000) {
        cfg->gpio_coalesce_ms = (int)v;
    }
    LOGI("config: gpio_evt=%d pins=%s db=%dms co=%dms",
         cfg->gpio_evt_enable, pins, cfg->gpio_debounce_ms,
         cfg->gpio_coalesce_ms);
#endif

    LOGI("config: wifi_ssid=%s ws_url=%s tls_skip=%d token=%s",
         cfg->wifi_ssid, cfg->ws_url, cfg->tls_skip_verify,
         cfg->ws_token[0] ? "(set)" : "(none)");
    LOGI("config: device_id=%s", cfg->device_id);
}
