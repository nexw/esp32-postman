/*
 * prov_web.h - AP web provisioning (M4)
 *
 * softAP "ESP-Postman-<MAC6>" + captive portal (DNS -> 192.168.4.1) +
 * configuration web page. Saving the form writes the NVS cfg keys and
 * reboots the device into normal operation.
 */
#pragma once

#include "esp_err.h"

/* Boot entry: nothing is initialized yet (no WiFi running).
 * Brings up the AP + portal and returns once they are running;
 * the caller then loops forever (a reboot happens only after saving). */
esp_err_t prov_web_start_boot(void);

/* Runtime entry: WiFi is up in STA mode (esp_wifi_init already done).
 * Stops STA (wifi_mgr_stop must be called by the caller first), switches
 * to the provisioning AP and starts the portal. */
esp_err_t prov_web_start_after_sta(void);

/* True while the provisioning mode is active. */
bool prov_web_active(void);
