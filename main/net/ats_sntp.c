#include "ats_sntp.h"

#include <stdlib.h>
#include <time.h>

#include "esp_log.h"
#include "esp_netif_sntp.h"

static const char *TAG = "ats_sntp";
static bool s_started;
static volatile bool s_synced;

static void on_sync(struct timeval *tv)
{
    (void)tv;
    s_synced = true;
    ESP_LOGI(TAG, "SNTP time synchronized");
}

void ats_sntp_start(void)
{
    if (s_started) {
        return;
    }
    s_started = true;

    /* Local time, not UTC: the panel's own clock is
     * local. Hardcoded to Europe/Amsterdam, see this module's header. */
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();

    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    config.sync_cb = on_sync;
    esp_err_t err = esp_netif_sntp_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_netif_sntp_init failed: %s", esp_err_to_name(err));
    }
}

bool ats_sntp_get_local_now(void *ctx, ats_datetime_t *out)
{
    (void)ctx;
    if (!s_synced) {
        return false;
    }

    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    out->year = (uint16_t)(tm_now.tm_year + 1900);
    out->month = (uint8_t)(tm_now.tm_mon + 1);
    out->day = (uint8_t)tm_now.tm_mday;
    out->hour = (uint8_t)tm_now.tm_hour;
    out->minute = (uint8_t)tm_now.tm_min;
    out->second = (uint8_t)tm_now.tm_sec;
    out->flag = true; /* panel_clock.c forces this anyway before writing */
    return true;
}
