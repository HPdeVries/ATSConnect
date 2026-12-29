#pragma once

/* Zones believed latched-in-alarm -- the alarm-latch design.
 *
 * An ARRAY OF ZONE NUMBERS, deliberately not a bit-per-zone bitmap like
 * mqtt_retained_cleanup.c's ats_cleanup_set_t: a bitmap keyed on zone number
 * needs a ceiling, and real installations exceed the obvious one -- the
 * ATS4001 rig numbers a zone 200 while
 * ATS_MODEL_MAX_ZONES is 128. Silently dropping such a zone would mean a
 * latched alarm that never persists: an UNDER-report, the one failure
 * direction this design must not have. Capacity is bounded by how many
 * zones the model can hold, not by how they are numbered, so overflow from
 * ats_alarm_latch_from_model() is structurally impossible.
 *
 * Portable C, no ESP-IDF dependency, host-testable -- same split as
 * mqtt_retained_cleanup.c (this module) and the future ESP-IDF-only NVS
 * glue (build plan Stage 4's alarm_latch_store.c/.h). Lives in model/
 * rather than mqtt/ because both panel/ (the session) and mqtt/ (the
 * publisher) depend on it, and both already include model/.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "panel_model.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ATS_ALARM_LATCH_MAX     ATS_MODEL_MAX_ZONES
#define ATS_ALARM_LATCH_VERSION 1

typedef struct {
    uint16_t count;
    uint16_t numbers[ATS_ALARM_LATCH_MAX]; /* ascending, unique */
} ats_alarm_latch_t;

void ats_alarm_latch_clear(ats_alarm_latch_t *l);
bool ats_alarm_latch_contains(const ats_alarm_latch_t *l, uint16_t zone);

/* Adds or removes `zone` (1-based, the panel's own numbering) from the set,
 * keeping `numbers[]` sorted ascending and unique. Returns true if the set
 * actually changed -- false for adding an already-present zone, removing an
 * absent one, or adding to an already-full set (cannot happen when the set
 * is built via ats_alarm_latch_from_model(), since that can never exceed
 * ATS_MODEL_MAX_ZONES entries). `zone == 0` is not a representable panel
 * zone number and is silently rejected either way. */
bool ats_alarm_latch_put(ats_alarm_latch_t *l, uint16_t zone, bool latched);

bool ats_alarm_latch_equal(const ats_alarm_latch_t *a, const ats_alarm_latch_t *b);

/* Every zone in `m` with .alarm true, ascending. Clears `out` first. */
void ats_alarm_latch_from_model(ats_alarm_latch_t *out, const ats_panel_model_t *m);

/* Wire format: [version:u8][count:u16 LE][count x zone:u16 LE]. Explicit
 * byte packing, never a raw struct write -- the blob outlives the build
 * that wrote it (Stage 4's NVS store), and struct padding/endianness is not
 * part of the contract.
 *
 * ats_alarm_latch_serialize() returns the number of bytes written, or 0 if
 * `cap` is too small for `l`'s current content -- nothing is written in
 * that case.
 *
 * ats_alarm_latch_deserialize() returns false (and leaves `*out` cleared)
 * for a short buffer, a wrong version byte, or a `count` that exceeds
 * ATS_ALARM_LATCH_MAX or the bytes actually available -- a corrupt or
 * foreign blob is treated as "nothing latched", the same safe-empty
 * starting state a first-ever boot has, never as a crash or a partial
 * read. */
size_t ats_alarm_latch_serialize(const ats_alarm_latch_t *l, uint8_t *out, size_t cap);
bool   ats_alarm_latch_deserialize(ats_alarm_latch_t *out, const uint8_t *in, size_t len);

#ifdef __cplusplus
}
#endif
