/*
 * http_exec.h - single-flight HTTP/1.1 task executor (protocol v3)
 *
 * Consumes task frames {"v":3,"type":"task","id":..,"http":{...}}
 * (owned cJSON root), executes them with esp_http_client on a dedicated
 * task, and reports {"v":3,"type":"result",...} through the registered
 * sender callback (the WS link).
 *
 * Single-flight semantics: while one job is executing, new tasks are
 * rejected (submit returns ESP_ERR_INVALID_STATE) and the caller replies
 * error:"busy". Results are best effort; the server owns timeouts.
 */
#pragma once

#include "esp_err.h"
#include "cJSON.h"

/* JSON frame sender installed by the app (thread-safe WS send). */
typedef esp_err_t (*http_exec_send_cb_t)(const char *json, int len, void *ctx);

/* Create the job queue + executor task. tls_skip disables certificate
 * verification for https:// targets (LAN IP / self-signed). */
esp_err_t http_exec_init(bool tls_skip);

/* Sender used for result frames. */
esp_err_t http_exec_set_sender(http_exec_send_cb_t send_fn, void *ctx);

/* Hand a parsed task to the executor. Takes ownership of task_root
 * (cJSON_Delete) on success. Returns ESP_ERR_INVALID_STATE when busy. */
esp_err_t http_exec_submit(cJSON *task_root);

/* True while a job is executing (single flight). */
bool http_exec_busy(void);
