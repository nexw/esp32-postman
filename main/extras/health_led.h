/*
 * health_led.h - WS2812 RGB status LED with blink patterns
 *
 * Board: YD-ESP32-23 (ESP32-S3-DevKitC-1 clone), RGB LED = WS2812 @ GPIO48.
 * Behavior: states are indicated by BLINK patterns; WiFi lost at runtime
 * (outside BOOT/AP_CFG/WIFI_WAIT) forces SOLID RED.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    PM_LED_BOOT = 0,     /* blue blink      : startup */
    PM_LED_AP_CFG,       /* magenta blink   : softAP provisioning */
    PM_LED_WIFI_WAIT,    /* solid red       : no network */
    PM_LED_WS_CONNECT,   /* orange blink    : WS connecting/reconnecting */
    PM_LED_WS_READY,     /* green slow blink: WS connected */
    PM_LED_TASK,         /* green fast blink: executing a task */
} pm_led_state_t;

/* Init LED strip + start the blink driver task (no-op when disabled). */
esp_err_t health_led_init(void);

/* Select the blink pattern for a state. */
void health_led_set_state(pm_led_state_t state);
