/*
 * ntp_sync.c - SNTP time sync helpers
 */
#include "sdkconfig.h"

#if CONFIG_PM_EXTRAS_ENABLE

#include <string.h>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_sntp.h"
#include "esp_log.h"

#include "logging.h"
#include "ntp_sync.h"

LOG_TAG_DEF("ntp_sync");

#define TIME_VALID_EPOCH 1704067200L  /* 2024-01-01T00:00:00Z */

static bool s_started = false;

esp_err_t ntp_sync_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    /* Primary: ntp.aliyun.com; fallback: cn.pool.ntp.org. On networks that
     * only allow egress 80/443 (UDP 123 blocked), point server 0 at an
     * internal NTP host instead.
     * lwIP SNTP queries one server per poll and rotates on failure: keep
     * CONFIG_LWIP_SNTP_MAX_SERVERS >= actual count (see sdkconfig.defaults). */
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "cn.pool.ntp.org");
    esp_sntp_init();
    s_started = true;
    LOGI("SNTP started");
    return ESP_OK;
}

static bool time_is_valid(void)
{
    struct timeval tv = {0};
    gettimeofday(&tv, NULL);   /* v6.0: standard libc gettimeofday, sntp updates the system clock */
    return tv.tv_sec > TIME_VALID_EPOCH;
}

bool ntp_sync_wait(int timeout_ms)
{
    int waited = 0;
    while (waited < timeout_ms) {
        if (time_is_valid()) {
            LOGI("NTP time synced");
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
        waited += 500;
    }
    LOGW("NTP sync timeout (%d ms)", timeout_ms);
    return false;
}

time_t ntp_sync_now(void)
{
    struct timeval tv = {0};
    gettimeofday(&tv, NULL);
    if (tv.tv_sec <= TIME_VALID_EPOCH) {
        return 0;
    }
    return (time_t)tv.tv_sec;
}

void ntp_sync_format_iso8601(time_t t, char *buf, size_t len)
{
    struct tm tm_utc;
    gmtime_r(&t, &tm_utc);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
}

void ntp_sync_epoch_to_iso8601(int64_t epoch, char *buf, size_t len)
{
    time_t t = (time_t)epoch;
    ntp_sync_format_iso8601(t, buf, len);
}

#endif /* CONFIG_PM_EXTRAS_ENABLE */
