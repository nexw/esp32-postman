/*
 * ntp_sync.h - SNTP time sync helpers
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"

/* Configure + start SNTP (UTC). Safe to call once. */
esp_err_t ntp_sync_start(void);

/* Block up to timeout_ms until time is valid (year >= 2024). */
bool ntp_sync_wait(int timeout_ms);

/* Current epoch seconds (0 if not synced). */
time_t ntp_sync_now(void);

/* Format epoch as ISO8601 UTC "YYYY-MM-DDTHH:MM:SSZ". */
void ntp_sync_format_iso8601(time_t t, char *buf, size_t len);

/* Epoch seconds -> ISO8601 UTC. */
void ntp_sync_epoch_to_iso8601(int64_t epoch, char *buf, size_t len);
