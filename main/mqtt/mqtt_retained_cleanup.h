#pragma once

/* Stale retained-entity cleanup -- the design notes.
 *
 * A zone or area that disappears from the panel's model (reprogrammed away,
 * or a table read that used to be bigger) leaves its retained MQTT topics
 * behind forever: discovery configs, state, attributes, bypass/state. HA
 * keeps showing a dead entity across every restart, since nothing ever
 * un-publishes it. This module is the diff that decides which object IDs
 * need an empty retained payload -- comparing the set of object IDs
 * published *last time* (persisted in NVS by the caller) against the set
 * the model has *right now*.
 *
 * The dangerous failure mode, and the reason this is its own host-tested
 * module rather than inline logic in mqtt_publisher.c: a too-fast panel
 * reconnect can return a genuinely PARTIAL table read -- the project's own
 * constraint, "7 zones with 0 areas is a real observed result... treat any
 * zero count as retryable, never as nothing programmed". A naive diff run
 * against that partial read would delete every area entity a customer has.
 * ats_cleanup_diff()'s zero-count guard exists specifically to make that
 * failure impossible to reach by construction, not by caller discipline --
 * see its own doc comment and test/host/test_mqtt_retained_cleanup.c's
 * "a zero count wipes nothing" case.
 *
 * Portable C, no ESP-IDF dependency, host-testable -- same split as every
 * other portable/ESP-IDF-only module in mqtt/ (mqtt_publisher.c's own top
 * comment). The ESP-IDF-only half (reading the model to build the current
 * set, reading/writing the persisted set to/from NVS, actually publishing
 * the empty payloads) lives in mqtt_publisher.c, the one place that already
 * holds the model mutex and the MQTT publish primitive.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "panel_model.h" /* ATS_MODEL_MAX_ZONES / ATS_MODEL_MAX_AREAS */

#ifdef __cplusplus
extern "C" {
#endif

/* (128 + 31) / 32 = 4 words = 16 bytes -- matches the own
 * "16 B zones + 2 B areas" sizing exactly, since ATS_MODEL_MAX_ZONES is 128
 * and ATS_MODEL_MAX_AREAS is 16 (fits one uint16_t). */
#define ATS_CLEANUP_ZONE_WORDS ((ATS_MODEL_MAX_ZONES + 31) / 32)

typedef struct {
    uint32_t zone_bits[ATS_CLEANUP_ZONE_WORDS]; /* bit (number-1), 16 B */
    uint16_t area_bits;                         /* bit (number-1), 2 B */
    /* ATS_MODEL_MAX_OUTPUTS is 32 -- fits exactly in one word, bit (number-1). */
    uint32_t output_bits;
} ats_cleanup_set_t;

void ats_cleanup_set_clear(ats_cleanup_set_t *set);

/* Marks zone/area/output `number` (1-based, the panel's own numbering, or
 * the operator's own numbering for an output) as present in `set`. Silently
 * ignored if out of range -- same "not a representable number, nothing to
 * mark" discipline as mqtt_publisher.c's own
 * ats_mqtt_publisher_mark_zone()/mark_area(). */
void ats_cleanup_set_mark_zone(ats_cleanup_set_t *set, uint16_t number);
void ats_cleanup_set_mark_area(ats_cleanup_set_t *set, uint8_t number);
void ats_cleanup_set_mark_output(ats_cleanup_set_t *set, uint8_t number);

typedef struct {
    uint16_t zone_numbers[ATS_MODEL_MAX_ZONES];
    unsigned zone_count;
    uint8_t  area_numbers[ATS_MODEL_MAX_AREAS];
    unsigned area_count;
    uint8_t  output_numbers[ATS_MODEL_MAX_OUTPUTS];
    unsigned output_count;
} ats_cleanup_stale_t;

/* The diff itself: every zone/area/output number set in `old_set` but not
 * in `new_set` is "stale" -- published last time, gone from the model now,
 * needs an empty retained payload. `current_zone_count`/`current_area_count`
 * are the model's OWN counts right now (not derived from `new_set`, which a
 * caller could in principle build wrong) -- the guard this function exists
 * for.
 *
 * Returns false, leaves the ZONE/AREA halves of `*stale_out` zeroed, and
 * sets `*skip_reason_out` to a static string explaining why, WITHOUT
 * computing the zone/area diff at all, when either count is 0. This is
 * deliberate and absolute: a genuinely empty panel (zero zones, zero areas)
 * is indistinguishable on the wire from a too-fast reconnect's partial
 * table read (the project's own constraint), so the only safe behaviour is to
 * never treat a zero count as authoritative for a destructive operation.
 * The caller is expected to skip saving the zone/area halves of the new set
 * too when this returns false, so the next genuinely-complete discovery
 * gets another chance to diff correctly -- see this module's own header
 * comment.
 *
 * `stale_out->output_numbers`/`output_count` are populated UNCONDITIONALLY,
 * including when this returns false -- outputs are config-driven
 * (app_config.h's output_list), never panel-discovered, so unlike
 * zones/areas there is no "too-fast reconnect returned a partial table"
 * risk to guard against; `enter_ready()` just replays a fixed in-memory
 * list, no panel round-trip that can fail partway. An empty output list is
 * a normal, common config, not an ambiguous signal. The caller must persist
 * the output half of the new set (and publish its stale entries)
 * regardless of this function's return value.
 *
 * Returns true otherwise (including when the diff finds nothing stale).
 * `skip_reason_out` may be NULL if the caller doesn't log it. */
bool ats_cleanup_diff(const ats_cleanup_set_t *old_set, const ats_cleanup_set_t *new_set,
                       unsigned current_zone_count, unsigned current_area_count,
                       ats_cleanup_stale_t *stale_out, const char **skip_reason_out);

#ifdef __cplusplus
}
#endif
