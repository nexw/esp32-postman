/*
 * logging.h - tag-scoped ESP_LOG wrapper
 * Usage:
 *   #include "logging.h"
 *   LOG_TAG_DEF("my_module");   // in .c file (once)
 *   LOGI("hello %d", 42);
 */
#pragma once

#include "esp_log.h"

#define LOG_TAG_DEF(tag) static const char *TAG = (tag)
#define LOGE(fmt, ...)   ESP_LOGE(TAG, fmt, ##__VA_ARGS__)
#define LOGW(fmt, ...)   ESP_LOGW(TAG, fmt, ##__VA_ARGS__)
#define LOGI(fmt, ...)   ESP_LOGI(TAG, fmt, ##__VA_ARGS__)
#define LOGD(fmt, ...)   ESP_LOGD(TAG, fmt, ##__VA_ARGS__)
