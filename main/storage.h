/*
 * storage.h - NVS wrapper (runtime config)
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "config.h"

/* Runtime configuration, loaded once at boot (NVS over Kconfig defaults). */
typedef struct {
    char wifi_ssid[CFG_MAX_SSID_LEN];
    char wifi_psk[CFG_MAX_PSK_LEN];
    char ws_url[CFG_MAX_URL_LEN];
    char ws_token[CFG_MAX_TOKEN_LEN];
    bool tls_skip_verify;      /* wss: skip certificate/CN verification */
    char device_id[CFG_MAX_ID_LEN];

    /* GPIO switch event input (extras only) */
    bool gpio_evt_enable;
    int  gpio_pins[CFG_GPIO_SW_MAX];
    int  gpio_pin_count;
    int  gpio_debounce_ms;
    int  gpio_coalesce_ms;
} postman_config_t;

/* Initialize NVS flash (idempotent; formats on first boot). */
esp_err_t storage_init(void);

/* Load config: NVS values, falling back to Kconfig defaults.
 * device_id is auto-generated from MAC (last 6 hex digits) when absent. */
void storage_load_config(postman_config_t *cfg);

/* Generic NVS helpers. */
esp_err_t storage_get_str(const char *ns, const char *key, char *out, size_t len);
esp_err_t storage_set_str(const char *ns, const char *key, const char *val);
esp_err_t storage_get_i32(const char *ns, const char *key, int32_t *out);
esp_err_t storage_set_i32(const char *ns, const char *key, int32_t val);
