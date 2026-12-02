/*
 * gpio_evt.h - GPIO switch input events (protocol v3, extras)
 *
 * Polls a set of toggle-switch inputs (internal pull-up enabled; a switch
 * to GND reads level 0), debounces level changes and reports them up as
 * gpio frames:
 *   {"v":3,"type":"gpio","seq":12,
 *    "events":[{"pin":4,"level":1,"edge":"rise","seq":12}, ...]}
 *
 * - seq is a per-boot monotonic counter so the server can detect gaps
 *   after a reconnect hello resets the baseline.
 * - Toggles within the coalescing window are merged into one frame
 *   (<= CFG_GPIO_EVT_FRAME_MAX entries).
 * - The device reports physical pins/levels only: the business meaning of
 *   each switch lives on the server (Node-RED) side.
 * - Transient semantics: while the WS link is down a send fails and the
 *   change is dropped (no buffering on the device).
 */
#pragma once

#include "esp_err.h"

/* JSON frame sender installed by the app (thread-safe WS send). */
typedef esp_err_t (*gpio_evt_send_fn_t)(const char *json, int len, void *ctx);

typedef struct {
    const int *pins;        /* physical GPIO numbers */
    int  pin_count;         /* 1..CFG_GPIO_SW_MAX */
    int  debounce_ms;       /* hold time before an edge is accepted */
    int  coalesce_ms;       /* merge window for one gpio frame */
} gpio_evt_cfg_t;

/* Configure the pins and start the polling task. */
esp_err_t gpio_evt_start(const gpio_evt_cfg_t *cfg,
                         gpio_evt_send_fn_t send_fn, void *ctx);

/* Stop the task (idempotent). */
void gpio_evt_stop(void);
