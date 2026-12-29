#pragma once

/* Cheap, portable pre-check on a candidate firmware image.
 * Deliberately the ONLY part of the OTA
 * feature split out of ats_ota.c/.h: everything else there is ESP-IDF-only
 * (esp_ota_ops, esp_https_ota), but this one check has no such dependency
 * and is worth host-testing on its own, same split this project already
 * uses elsewhere (ats_sha256.c's algorithm vs. web_server.c's ESP-IDF glue).
 *
 * Portable C, no ESP-IDF dependency, host-testable (test/host/test_ats_ota_image.c).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ESP-IDF's own app image magic byte (esp_app_format.h's ESP_IMAGE_HEADER_MAGIC). */
#define ATS_OTA_IMAGE_MAGIC 0xE9

/* True if `buf` (however many bytes are actually available so far, e.g.
 * from the first httpd_req_recv() chunk of an upload) starts with the ESP32
 * app image magic byte. False (including for len==0 -- "not enough data
 * yet" is not "yes") otherwise.
 *
 * This is a fast, cheap first check to reject an obviously-wrong upload
 * (the wrong file entirely) with a clear web UI error, BEFORE streaming
 * megabytes into flash -- it is NOT a substitute for esp_ota_end()'s own
 * full validation (checksum, and with the design's signed-OTA
 * config, signature verification), which is what actually decides whether
 * an image is accepted. A file that passes this check can still be
 * rejected later; that's correct and expected. */
bool ats_ota_looks_like_esp_image(const uint8_t *buf, size_t len);

/* Magic of a pre-encrypted image: the component's own
 * `esp_enc_img_magic`, 0x0788b6cf, stored little-endian -- so the first four
 * bytes on the wire are CF B6 88 07. Verified against a real encrypted
 * artifact, not taken from the header alone.
 *
 * Four bytes are compared, not one. A 4-byte magic is available for free here
 * and matching only the first byte would be weaker than what the format
 * actually offers -- unlike ATS_OTA_IMAGE_MAGIC above, which genuinely is one
 * byte wide. */
#define ATS_OTA_ENC_IMAGE_MAGIC_0 0xCF
#define ATS_OTA_ENC_IMAGE_MAGIC_1 0xB6
#define ATS_OTA_ENC_IMAGE_MAGIC_2 0x88
#define ATS_OTA_ENC_IMAGE_MAGIC_3 0x07

/* True if `buf` starts with the pre-encrypted image magic. False when fewer
 * than four bytes are available -- "not enough data yet" is not "yes", the
 * same rule ats_ota_looks_like_esp_image() follows.
 *
 * Why this matters for the error message, which is the whole point: without
 * it, an encrypted upload is rejected by the plain-image check above with
 * "missing the ESP32 image header" -- telling a tester who uploaded exactly
 * the right file that it is the wrong kind of file. With both checks, the two
 * cases can be told apart and named. */
bool ats_ota_looks_like_encrypted_image(const uint8_t *buf, size_t len);

#ifdef __cplusplus
}
#endif
