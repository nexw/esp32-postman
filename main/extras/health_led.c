/*
 * health_led.c - WS2812 RGB status LED with blink patterns
 *
 * Board: YD-ESP32-23 (ESP32-S3-DevKitC-1 clone), RGB LED = WS2812 @ GPIO48.
 */
#include "sdkconfig.h"

#if CONFIG_PM_EXTRAS_ENABLE

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "led_strip.h"
#include "led_strip_rmt.h"
#include "sdkconfig.h"

#include "logging.h"
#include "health_led.h"
#include "wifi_mgr.h"

LOG_TAG_DEF("health_led");

#define LED_TASK_STACK   2048
#define LED_TASK_PRIO    1
#define LED_TASK_TICK_MS 50

typedef enum {
    LED_PATTERN_BLINK, /* on_ms on, off_ms off, repeat */
    LED_PATTERN_SOLID  /* always on */
} led_pattern_t;

typedef struct {
    uint8_t       r, g, b;
    led_pattern_t pattern;
    uint32_t      on_ms;
    uint32_t      off_ms;
} led_mode_t;

static led_strip_handle_t s_strip = NULL;
static volatile led_mode_t s_mode = { 0, 0, 0, LED_PATTERN_BLINK, 150, 700 };
static volatile pm_led_state_t s_state = PM_LED_BOOT;

/* ------------------------------------------------------------------ */
/* Mode table                                                          */
/* ------------------------------------------------------------------ */

static led_mode_t mode_for_state(pm_led_state_t state)
{
    switch (state) {
    case PM_LED_BOOT:      return (led_mode_t){ 0, 0, 255, LED_PATTERN_BLINK, 150, 700 };    /* blue blink       */
    case PM_LED_AP_CFG:    return (led_mode_t){ 255, 0, 255, LED_PATTERN_BLINK, 150, 700 };  /* magenta blink    */
    case PM_LED_WIFI_WAIT: return (led_mode_t){ 255, 0, 0, LED_PATTERN_SOLID, 0, 0 };        /* solid red        */
    case PM_LED_WS_CONNECT:return (led_mode_t){ 255, 128, 0, LED_PATTERN_BLINK, 150, 700 };  /* orange blink     */
    case PM_LED_WS_READY:  return (led_mode_t){ 0, 255, 0, LED_PATTERN_BLINK, 150, 1500 };   /* green slow blink */
    case PM_LED_TASK:      return (led_mode_t){ 0, 255, 0, LED_PATTERN_BLINK, 75, 150 };     /* green fast blink */
    default:               return (led_mode_t){ 0, 0, 0, LED_PATTERN_BLINK, 150, 700 };
    }
}

/* ------------------------------------------------------------------ */
/* Driver task                                                         */
/* ------------------------------------------------------------------ */

static void set_pixel(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_strip) {
        return;
    }
    led_strip_set_pixel(s_strip, 0, r, g, b);
    led_strip_refresh(s_strip);
}

static void led_task(void *arg)
{
    (void)arg;
    led_mode_t mode = s_mode;
    bool led_on = false;

    for (;;) {
        /* Runtime offline check: solid red whenever WiFi is lost (except
         * during BOOT / AP provisioning / while we are already waiting). */
        led_mode_t cur = s_mode;
        pm_led_state_t st = s_state;
        if (st != PM_LED_BOOT && st != PM_LED_AP_CFG && st != PM_LED_WIFI_WAIT
            && !wifi_mgr_is_connected()) {
            cur = (led_mode_t){ 255, 0, 0, LED_PATTERN_SOLID, 0, 0 };
        }

        if (memcmp(&cur, &mode, sizeof(mode)) != 0) {
            mode = cur;
            led_on = false; /* restart pattern on mode change */
        }

        if (mode.pattern == LED_PATTERN_SOLID) {
            set_pixel(mode.r, mode.g, mode.b);
            vTaskDelay(pdMS_TO_TICKS(LED_TASK_TICK_MS));
            continue;
        }

        uint32_t on_ms = mode.on_ms > 0 ? mode.on_ms : 100;
        uint32_t off_ms = mode.off_ms > 0 ? mode.off_ms : 100;
        if (led_on) {
            set_pixel(mode.r, mode.g, mode.b);
            vTaskDelay(pdMS_TO_TICKS(on_ms));
        } else {
            set_pixel(0, 0, 0);
            vTaskDelay(pdMS_TO_TICKS(off_ms));
        }
        led_on = !led_on;
    }
}

/* ------------------------------------------------------------------ */

esp_err_t health_led_init(void)
{
#if CONFIG_HEALTH_LED_ENABLE
    led_strip_config_t strip_cfg = {
        .strip_gpio_num = CONFIG_HEALTH_LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .flags = { .invert_out = false },
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .mem_block_symbols = 64,
        .flags = { .with_dma = false },
    };
    esp_err_t err = led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_strip);
    if (err != ESP_OK) {
        LOGW("LED init failed: %s", esp_err_to_name(err));
        s_strip = NULL;
        return err;
    }
    led_strip_clear(s_strip);

    if (xTaskCreate(led_task, "health_led", LED_TASK_STACK, NULL,
                    LED_TASK_PRIO, NULL) != pdPASS) {
        LOGW("LED task create failed");
    }
    LOGI("health LED ready (GPIO%d, blink mode)", CONFIG_HEALTH_LED_GPIO);
#endif
    return ESP_OK;
}

void health_led_set_state(pm_led_state_t state)
{
    s_state = state;
    s_mode = mode_for_state(state);
}

#endif /* CONFIG_PM_EXTRAS_ENABLE */
