/*
 * ws_link.h - thin wrapper around esp_websocket_client (vendor component)
 *
 * Responsibilities:
 *  - ws:// and wss:// connections with optional Bearer token header
 *  - automatic reconnection (fixed 5s interval, esp_websocket_client built-in)
 *  - text-message assembly (fragmented frames are merged, capped)
 *  - event callbacks run on the websocket client task; payload passed to
 *    WS_EVT_RX_TEXT is only valid for the duration of the callback.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

typedef enum {
    WS_EVT_CONNECTED = 0,    /* link is up; send hello here */
    WS_EVT_DISCONNECTED,     /* link went down (auto-reconnect follows) */
    WS_EVT_RX_TEXT,          /* one complete text message (payload, len) */
} ws_link_evt_t;

typedef struct ws_link ws_link_t;

typedef void (*ws_link_cb_t)(ws_link_evt_t evt, const char *payload, int len,
                             void *ctx);

/* Create a link (no connection yet). uri must be ws:// or wss://.
 * bearer_token may be NULL/empty; tls_skip_verify disables certificate
 * verification for wss (LAN IP / self-signed servers). */
ws_link_t *ws_link_create(const char *uri, const char *bearer_token,
                          bool tls_skip_verify);

/* Register the event callback (before start). */
void ws_link_set_cb(ws_link_t *l, ws_link_cb_t cb, void *ctx);

/* Start connecting; returns once the client task is running. */
esp_err_t ws_link_start(ws_link_t *l);

/* Send one complete text message. ESP_OK when the frame was queued. */
esp_err_t ws_link_send_text(ws_link_t *l, const char *data, int len);

/* True while the WS link is up. */
bool ws_link_connected(const ws_link_t *l);

/* Stop + free everything. */
void ws_link_destroy(ws_link_t *l);
