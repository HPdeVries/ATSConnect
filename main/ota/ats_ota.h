#pragma once

/* Firmware update by direct web upload. There is no update server, no
 * update check and no download path: the operator picks a file on the
 * Firmware page and the browser streams it here, so updating works with no
 * internet access at all.
 *
 * Every image is verified by esp_ota_end(): its checksum, plus -- because
 * CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT is on -- its RSA-3072
 * signature, checked against the key that signed the RUNNING firmware.
 * An unsigned or differently signed image is never selected for boot. This
 * protects the web upload only; without Secure Boot, anyone with USB access
 * to the board can still flash anything. See docs/FIRMWARE_UPDATES.md.
 *
 * Rollback: CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE plus
 * ats_ota_confirm_boot_ok(). A new image that crashes before confirming
 * itself is replaced by the previous one on the next boot.
 */

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Call once, after every step in app_main() that can still abort. A no-op
 * returning true unless the running image is still pending verification. */
bool ats_ota_confirm_boot_ok(void);

/* Running app version, never NULL. */
const char *ats_ota_running_version(void);

/* Begins a streamed upload to the inactive OTA partition and pauses
 * notification delivery. Returns false, with nothing changed, if an upload
 * is already in progress or the partition cannot be opened. */
bool ats_ota_upload_begin(void);

/* Feeds one chunk. Returns false on the first failure, having already
 * aborted internally. */
bool ats_ota_upload_write(const void *data, size_t len);

/* Verifies the image and selects it for the next boot. On false the current
 * firmware keeps running untouched. On true the caller must esp_restart(). */
bool ats_ota_upload_finish(void);

/* Abandons an upload and resumes notifications. Safe when none is active. */
void ats_ota_upload_abort(void);

#ifdef __cplusplus
}
#endif
