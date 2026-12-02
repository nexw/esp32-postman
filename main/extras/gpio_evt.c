/*
 * gpio_evt.c - GPIO switch input events (protocol v3, extras)
 *
 * Polling design (deliberate): inputs sampled every 10 ms costs almost
 * nothing on the ESP32-S3 and avoids ISR + FreeRTOS-queue plumbing while
 * keeping the same debounce behaviour as the BOOT button poller in main.c.
 *
 * State machine per pin: a level must hold for debounce_ms before it is
 * accepted as a change; accepted changes are queued in a small buffer and
 * flushed as one gpio frame once the coalescing window elapses (or the
 * buffer is full). seq increments per accepted change, per boot.
 */
#include "sdkconfig.h"

#if CONFIG_PM_EXTRAS_ENABLE

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "cJSON.h"

#include "logging.h"
#include "config.h"
#include "gpio_evt.h"

LOG_TAG_DEF("gpio_evt");

#define EVT_TASK_STACK 3072
#define EVT_TASK_PRIO  3
/* Poll period must be >= 1 OS tick (configTICK_RATE_HZ is 100 Hz -> 10 ms).
 * A shorter vTaskDelayUntil period would trip the FreeRTOS assert
 * (xTimeIncrement <= 0) under jitter; vTaskDelay also tolerates drift. */
#define POLL_TICK_MS   10

typedef struct {
    int pin;
    int last_level;      /* level last accepted/reported (seeded at start) */
    int pend_level;      /* candidate opposite level while debouncing */
    int pend_count;      /* consecutive samples at pend_level */
} pin_state_t;

typedef struct {
    int  pin;
    int  level;
    uint32_t seq;
} evt_entry_t;

static pin_state_t        s_pins[CFG_GPIO_SW_MAX];
static int                s_pin_count = 0;
static int                s_debounce_ms = 20;
static int                s_coalesce_ms = 100;
static uint32_t           s_seq = 0;
static gpio_evt_send_fn_t s_send_fn = NULL;
static void              *s_send_ctx = NULL;
static TaskHandle_t       s_task = NULL;

static void send_gpio_frame(const evt_entry_t *ev, int n)
{
    cJSON *r = cJSON_CreateObject();
    if (!r) {
        return;
    }
    cJSON_AddNumberToObject(r, "v", 3);
    cJSON_AddStringToObject(r, "type", "gpio");
    cJSON_AddNumberToObject(r, "seq", (double)s_seq);
    cJSON *arr = cJSON_CreateArray();
    if (arr) {
        for (int i = 0; i < n; i++) {
            cJSON *o = cJSON_CreateObject();
            if (!o) {
                continue;
            }
            cJSON_AddNumberToObject(o, "pin", ev[i].pin);
            cJSON_AddNumberToObject(o, "level", ev[i].level);
            cJSON_AddStringToObject(o, "edge", ev[i].level ? "rise" : "fall");
            cJSON_AddNumberToObject(o, "seq", (double)ev[i].seq);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(r, "events", arr);
    }
    char *txt = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    if (!txt) {
        return;
    }
    esp_err_t err = s_send_fn ? s_send_fn(txt, (int)strlen(txt), s_send_ctx)
                              : ESP_ERR_INVALID_STATE;
    if (err == ESP_OK) {
        LOGI("gpio: sent %d change(s), seq=%u", n, s_seq);
    } else {
        LOGW("gpio: frame dropped (%s), %d change(s)", esp_err_to_name(err), n);
    }
    free(txt);
}

static void evt_task(void *arg)
{
    (void)arg;
    LOGI("gpio event task started (%d pin(s), debounce=%dms, coalesce=%dms)",
         s_pin_count, s_debounce_ms, s_coalesce_ms);
    evt_entry_t buf[CFG_GPIO_EVT_FRAME_MAX];
    int n = 0;
    uint64_t first_ms = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(POLL_TICK_MS));
        uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000ULL);

        /* 1) sample every pin; accept a change after debounce_ms hold. */
        for (int i = 0; i < s_pin_count; i++) {
            pin_state_t *p = &s_pins[i];
            int lv = gpio_get_level((gpio_num_t)p->pin);
            if (lv == p->last_level) {
                p->pend_count = 0;
                continue;
            }
            if (lv == p->pend_level) {
                p->pend_count++;
            } else {
                p->pend_level = lv;
                p->pend_count = 1;
            }
            if (p->pend_count * POLL_TICK_MS >= s_debounce_ms) {
                p->last_level = lv;
                p->pend_count = 0;
                if (n == 0) {
                    first_ms = now_ms;
                }
                if (n < CFG_GPIO_EVT_FRAME_MAX) {
                    buf[n].pin = p->pin;
                    buf[n].level = lv;
                    buf[n].seq = ++s_seq;
                    n++;
                }
            }
        }

        /* 2) flush on full buffer or when the coalescing window elapsed. */
        if (n > 0 && (n >= CFG_GPIO_EVT_FRAME_MAX
                      || now_ms - first_ms >= (uint64_t)s_coalesce_ms)) {
            send_gpio_frame(buf, n);
            n = 0;
            first_ms = 0;
        }
    }
}

esp_err_t gpio_evt_start(const gpio_evt_cfg_t *cfg,
                         gpio_evt_send_fn_t send_fn, void *ctx)
{
    if (s_task) {
        return ESP_OK;                       /* already running */
    }
    if (!cfg || !cfg->pins || cfg->pin_count <= 0
        || cfg->pin_count > CFG_GPIO_SW_MAX || !send_fn) {
        return ESP_ERR_INVALID_ARG;
    }

    uint64_t mask = 0;
    s_pin_count = 0;
    for (int i = 0; i < cfg->pin_count && s_pin_count < CFG_GPIO_SW_MAX; i++) {
        int pin = cfg->pins[i];
        if (pin < 0 || pin > 48 || (mask & (1ULL << pin))) {
            continue;                        /* skip invalid/duplicate */
        }
        mask |= (1ULL << pin);
        s_pins[s_pin_count].pin = pin;
        s_pins[s_pin_count].last_level =
            gpio_get_level((gpio_num_t)pin); /* seed: no boot-time report */
        s_pins[s_pin_count].pend_level = -1;
        s_pins[s_pin_count].pend_count = 0;
        s_pin_count++;
    }
    if (s_pin_count == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    gpio_config_t io = {
        .pin_bit_mask = mask,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,    /* switch to GND = level 0 */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        LOGE("gpio_config failed: %s", esp_err_to_name(err));
        return err;
    }

    s_debounce_ms = cfg->debounce_ms > 0 ? cfg->debounce_ms : 20;
    s_coalesce_ms = cfg->coalesce_ms > 0 ? cfg->coalesce_ms : 100;
    s_seq = 0;
    s_send_fn = send_fn;
    s_send_ctx = ctx;

    char pins[80] = "";
    for (int i = 0; i < s_pin_count; i++) {
        char tmp[8];
        snprintf(tmp, sizeof(tmp), "%s%d", i ? "," : "", s_pins[i].pin);
        strncat(pins, tmp, sizeof(pins) - strlen(pins) - 1);
    }
    LOGI("gpio switches on %s (pull-up, active low)", pins);

    if (xTaskCreate(evt_task, "gpio_evt", EVT_TASK_STACK, NULL, EVT_TASK_PRIO,
                    &s_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void gpio_evt_stop(void)
{
    if (s_task) {
        vTaskDelete(s_task);
        s_task = NULL;
    }
}

#endif /* CONFIG_PM_EXTRAS_ENABLE */
