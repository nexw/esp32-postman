/*
 * config.h - compile-time parameters and NVS key definitions
 * (ESP32-Postman WS v3, ESP-IDF v6.0)
 */
#pragma once

#include <stdbool.h>
#include "sdkconfig.h"

#define FW_VERSION "esp32-postman/0.3.0"

/* ---- Compile-time defaults (overridable at runtime via NVS) ---- */
#define CFG_DEFAULT_WIFI_SSID     CONFIG_PM_WIFI_SSID
#define CFG_DEFAULT_WIFI_PSK      CONFIG_PM_WIFI_PSK
#define CFG_DEFAULT_WS_URL        CONFIG_PM_WS_URL
#define CFG_DEFAULT_WS_TOKEN      CONFIG_PM_WS_TOKEN
#define CFG_DEFAULT_TLS_SKIP      CONFIG_PM_WS_TLS_SKIP_VERIFY

/* HTTP executor defaults (M3; Kconfig only, no NVS override) */
#define CFG_HTTP_DEFAULT_TIMEOUT_MS CONFIG_PM_HTTP_TIMEOUT_MS
#define CFG_HTTP_RESP_BODY_MAX      CONFIG_PM_HTTP_RESP_BODY_MAX

/* AP provisioning defaults (extras) */
#if CONFIG_PM_EXTRAS_ENABLE
#define CFG_DEFAULT_AP_PSK       CONFIG_PM_PROV_AP_PSK
#define CFG_PROV_BTN_GPIO        CONFIG_PM_PROV_BTN_GPIO
#define CFG_PROV_BTN_HOLD_MS     CONFIG_PM_PROV_BTN_HOLD_MS
#define CFG_PROV_STA_FAILS       CONFIG_PM_PROV_STA_FAILS

/* GPIO switch event input defaults (extras) */
#define CFG_DEFAULT_GPIO_EVT_ON  CONFIG_PM_GPIO_EVT_ENABLE
#define CFG_DEFAULT_GPIO_PINS    CONFIG_PM_GPIO_SW_PINS
#define CFG_DEFAULT_GPIO_DB_MS   CONFIG_PM_GPIO_DEBOUNCE_MS
#define CFG_DEFAULT_GPIO_CO_MS   CONFIG_PM_GPIO_COALESCE_MS
#endif
#define CFG_GPIO_SW_MAX          8          /* max switch inputs */
#define CFG_GPIO_EVT_FRAME_MAX   8          /* entries per gpio frame */

/* ---- NVS namespaces ---- */
#define NVS_NS_CFG   "cfg"

/* ---- NVS keys (cfg namespace) ---- */
#define NVS_KEY_WIFI_SSID   "wifi_ssid"
#define NVS_KEY_WIFI_PSK    "wifi_psk"
#define NVS_KEY_WS_URL      "ws_url"
#define NVS_KEY_WS_TOKEN    "ws_token"
#define NVS_KEY_TLS_SKIP    "tls_skip"   /* i32: 0/1 */
#define NVS_KEY_DEVICE_ID   "device_id"
#define NVS_KEY_GPIO_SW     "gpio_sw"    /* str: "4,5,6,7" (extras) */
#define NVS_KEY_GPIO_DB     "gpio_db"    /* i32: ms (extras) */
#define NVS_KEY_GPIO_CO     "gpio_co"    /* i32: ms (extras) */

/* ---- Hard limits ---- */
#define CFG_MAX_SSID_LEN   33
#define CFG_MAX_PSK_LEN    64
#define CFG_MAX_URL_LEN    512
#define CFG_MAX_TOKEN_LEN  128
#define CFG_MAX_ID_LEN     32

/* ---- WebSocket link parameters ---- */
#define CFG_WS_BUFFER_SIZE      16384  /* rx frame buffer */
#define CFG_WS_MAX_MSG          32768  /* max assembled text message */
#define CFG_WS_TASK_STACK       8192
#define CFG_WS_NETWORK_TIMEOUT_MS 20000 /* covers wifi blips during handshake */
#define CFG_WS_RECONNECT_MS     5000
#define CFG_WS_PING_INTERVAL_S  10
#define CFG_WS_PINGPONG_TIMEOUT_S 30

/* ---- HTTP executor parameters (M3) ---- */
#define CFG_MAX_RID_LEN            64
#define CFG_HTTP_TASK_BODY_MAX     16384 /* inbound task body cap */
#define CFG_HTTP_REQ_HEADERS_MAX   16
#define CFG_HTTP_REQ_HDR_NAME_MAX  128
#define CFG_HTTP_REQ_HDR_VAL_MAX   512
#define CFG_HTTP_RESP_HDR_MAX      32
#define CFG_HTTP_RESP_HDR_LINE_MAX 300   /* "Name: value" line cap */
#define CFG_HTTP_EXEC_STACK        16384 /* esp_http_client_perform needs headroom */
