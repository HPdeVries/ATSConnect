#include "ats_ota.h"

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "notify_http.h"

static const char *TAG = "ats_ota";

static esp_ota_handle_t       s_upload_handle;
static const esp_partition_t *s_upload_partition;
static bool                   s_upload_in_progress;

bool ats_ota_confirm_boot_ok(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) != ESP_OK) {
        /* Nothing pending to confirm (e.g. CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
         * was off for this build, or otadata has no state recorded yet) --
         * not an error worth failing boot over. */
        return true;
    }
    if (state != ESP_OTA_IMG_PENDING_VERIFY) {
        return true; /* already confirmed, or not applicable -- every normal boot */
    }
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_mark_app_valid_cancel_rollback failed: %s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "OTA image confirmed valid -- rollback cancelled");
    return true;
}

const char *ats_ota_running_version(void)
{
    const esp_app_desc_t *desc = esp_app_get_description();
    return desc->version;
}

bool ats_ota_upload_begin(void)
{
    if (s_upload_in_progress) {
        ESP_LOGW(TAG, "upload_begin() called while one is already in progress -- ignored");
        return false;
    }
    s_upload_partition = esp_ota_get_next_update_partition(NULL);
    if (!s_upload_partition) {
        ESP_LOGE(TAG, "no OTA update partition available");
        return false;
    }
    /* Erase incrementally as sectors are written rather than the whole
     * partition up front, which would block an httpd worker for seconds. */
    esp_err_t err = esp_ota_begin(s_upload_partition, OTA_WITH_SEQUENTIAL_WRITES, &s_upload_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        return false;
    }
    s_upload_in_progress = true;
    ats_notify_http_pause();
    ESP_LOGI(TAG, "OTA upload started, target partition '%s'", s_upload_partition->label);
    return true;
}

bool ats_ota_upload_write(const void *data, size_t len)
{
    if (!s_upload_in_progress) {
        ESP_LOGW(TAG, "upload_write() with no upload in progress -- ignored");
        return false;
    }
    esp_err_t err = esp_ota_write(s_upload_handle, data, len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_write failed: %s -- aborting upload", esp_err_to_name(err));
        ats_ota_upload_abort();
        return false;
    }
    return true;
}

bool ats_ota_upload_finish(void)
{
    if (!s_upload_in_progress) {
        ESP_LOGW(TAG, "upload_finish() with no upload in progress -- ignored");
        return false;
    }
    s_upload_in_progress = false;

    /* The real validation happens inside esp_ota_end(): checksum, and (via
     * CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT) the signature check --
     * an unsigned or wrongly-signed image is rejected right here. */
    esp_err_t err = esp_ota_end(s_upload_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end rejected the image: %s", esp_err_to_name(err));
        ats_notify_http_resume();
        return false;
    }
    err = esp_ota_set_boot_partition(s_upload_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        ats_notify_http_resume();
        return false;
    }
    ESP_LOGI(TAG, "OTA image accepted and selected for next boot");
    /* Deliberately NOT resuming notifications here -- the caller reboots
     * immediately, so there is no window left for a delivery to matter,
     * and staying paused is simpler than a resume the reboot would make
     * moot a few lines later anyway. */
    return true;
}

void ats_ota_upload_abort(void)
{
    if (!s_upload_in_progress) {
        return;
    }
    s_upload_in_progress = false;
    esp_ota_abort(s_upload_handle);
    ats_notify_http_resume();
    ESP_LOGI(TAG, "OTA upload aborted, current firmware untouched");
}
