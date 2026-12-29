#pragma once

/* Device ID and MQTT topic string builders.
 *
 *All topics are `<base>/<device_id>/<suffix>`, where `base` is the
 * configurable `mqtt_base` (default `atsc`) and `device_id` is always
 * `atsc-<last 3 bytes of MAC, hex>` regardless of `base` -- a stable
 * per-device identifier (used in HA's `unique_id`/device registry) is a
 * different concern from a user's chosen topic namespace, even though
 * they coincide by default.
 *
 * Portable C, no ESP-IDF dependency, host-testable. The one ESP-IDF-only
 * input (the station MAC) is read by net_manager.c and handed in as a
 * plain 6-byte array, not read by this module directly.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* "atsc-XXXXXX" -- 5 + 6 + NUL = 12, rounded up for comfort. */
#define ATS_MQTT_DEVICE_ID_LEN 16

/* Formats "atsc-XXXXXX" from the last 3 bytes of `mac` (a 6-byte station
 * MAC) into `out`. `out_cap` must be at least ATS_MQTT_DEVICE_ID_LEN. */
void ats_mqtt_format_device_id(const uint8_t mac[6], char *out, size_t out_cap);

/* "<base>/<device_id>/<suffix>" -- the general case every other topic
 * builder below is a thin wrapper around. Returns the length written
 * (truncated if `out_cap` is too small, same convention as snprintf). */
size_t ats_mqtt_topic_join(const char *base, const char *device_id, const char *suffix,
                            char *out, size_t out_cap);

/* "<base>/<device_id>/zone/<n>/<leaf>" -- `leaf` is "state" or "attributes". */
size_t ats_mqtt_topic_zone(const char *base, const char *device_id, uint16_t zone,
                            const char *leaf, char *out, size_t out_cap);

/* "<base>/<device_id>/zone/<n>/bypass/<leaf>" -- `leaf` is "set" or "state".
 * A dedicated builder rather than every call site
 * spelling out "bypass/set"/"bypass/state" by hand via ats_mqtt_topic_zone()'s
 * generic `leaf` parameter -- one place owns the literal. */
size_t ats_mqtt_topic_zone_bypass(const char *base, const char *device_id, uint16_t zone,
                                   const char *leaf, char *out, size_t out_cap);

/* "<base>/<device_id>/area/<n>/<leaf>" -- `leaf` is "state" or "attributes". */
size_t ats_mqtt_topic_area(const char *base, const char *device_id, uint8_t area,
                            const char *leaf, char *out, size_t out_cap);

/* "<base>/<device_id>/output/<n>/<leaf>" -- `leaf` is "set" or "state".
 * `output` is one of app_config.h's operator-entered
 * output_list numbers (1-255), not a fixed range. */
size_t ats_mqtt_topic_output(const char *base, const char *device_id, uint8_t output,
                              const char *leaf, char *out, size_t out_cap);

/* "<base>/<device_id>/fault/<family>/<subject>/<leaf>" -- `family` is
 * fault_vocab.h's ats_fault_family_name() ("mains", "tamper", ...),
 * `subject` the device number (DATA4), `leaf` "state" ("Panel status"
 * plan, 2026-08-28). */
size_t ats_mqtt_topic_fault(const char *base, const char *device_id, const char *family, uint8_t subject,
                             const char *leaf, char *out, size_t out_cap);

/* "<discovery_prefix>/<component>/<device_id>/<object_id>/config" -- Home
 * Assistant's MQTT discovery topic shape, e.g.
 * component="binary_sensor", object_id="zone_1". */
size_t ats_mqtt_topic_ha_config(const char *discovery_prefix, const char *component,
                                 const char *device_id, const char *object_id,
                                 char *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
