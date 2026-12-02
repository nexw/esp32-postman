/*
 * wifi_mgr.h - STA WiFi connection manager with auto-reconnect
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/* Start STA WiFi (non-blocking) with the given credentials.
 * Returns ESP_ERR_INVALID_ARG when ssid is empty. */
esp_err_t wifi_mgr_start(const char *ssid, const char *psk);

/* True once a DHCP IP has been obtained (and until disconnect). */
bool wifi_mgr_is_connected(void);

/* Block up to timeout_ms for IP; returns ESP_OK when connected. */
esp_err_t wifi_mgr_wait_connected(int timeout_ms);

/* Current IP as string (may be empty). */
const char *wifi_mgr_ip_str(void);

/* Current AP RSSI in dBm (e.g. -45). ESP_OK when available. */
esp_err_t wifi_mgr_get_rssi(int8_t *rssi_out);

/* Stop STA operation (used before switching to the provisioning softAP).
 * Event handlers stay registered; wifi_mgr_start() can be called again. */
esp_err_t wifi_mgr_stop(void);
