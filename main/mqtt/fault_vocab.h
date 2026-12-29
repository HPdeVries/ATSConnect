#pragma once

/* Which DATA1 codes are one half of a device-fault/restore pair, and which
 * device family + polarity that pair belongs to -- firmware plan "Panel
 * status: fault entities, on-demand diagnostics, manual clock sync",
 * 2026-08-28.
 *
 * Deliberately a hand-checked code table, not a name-derived one. The
 * reference HomeAssistant integration (HomeAssistant/custom_components/
 * ats_classic/protocol.py's fault_stem()) derives fault families by
 * string-stripping event names at runtime, and checking that algorithm
 * against tools/ats_classic_drv_event_registry.txt shows it silently drops
 * dgp-batt-low/dgp-batt-missing: their fault-side name doesn't end in any
 * suffix the stripper knows, so it never stems to the same key as its
 * plain "...-restore" partner and the pair never enters the family map.
 * event_vocab.c's own precedent (and that change postmortem: "to make an event
 * classify reliably, add it to event_vocab.c -- never grow the keyword
 * list") already rejected this class of bug for /event classification; this
 * table applies the same discipline to fault-family detection. Every row
 * below is checked directly against the registry dump, not inferred from
 * naming convention.
 *
 * Subject device number is DATA4 for every row here (ev->params[2] in this
 * firmware's DATA2-relative indexing) -- independently confirmed by the
 * reference integration's own comment ("Confirmed for dgp-* (DATA4, e.g.
 * 16 = the panel, 1 = an expander)"), carried forward rather than
 * re-derived.
 *
 * Portable C, no ESP-IDF dependency, host-testable.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One family per exact wire prefix (dgp-, hll-, ras-), NOT merged across
 * bus families the way "battery_low" merges dgp-batt-low and hll-low-bat
 * above. Merging across bus families would be a real correctness bug, not
 * just a display choice: DGP, HLL and RAS each have their OWN independent
 * device numbering (DATA4 subject), so "DGP 1" and "RAS 1" are two
 * different physical devices that happen to share a number. A single
 * ATS_FAULT_FAMILY_TAMPER covering dgp-tamper, hll-tamper and ras-tamper
 * together would collide an expander's tamper with a keypad's tamper the
 * moment both existed as device 1 -- caught while designing the model key
 * (family, subject) as exactly that pair with no third dimension, before it
 * shipped. Every dgp-/hll-/ras- prefix in the registry gets its own family
 * below, one-for-one, for the same reason.
 *
 * battery_low and battery_missing (both dgp-only) are kept as separate
 * families rather than folded into one "battery" family (the reference
 * integration's choice) -- different physical conditions an installer needs
 * to tell apart, and unifying them is exactly the kind of judgement call
 * that produced the silent-drop bug documented above.
 *
 * The two OFFLINE/online families have inverted polarity: the HA entity is
 * ON when the device is PRESENT, unlike every other family where ON means a
 * fault is active. */
typedef enum {
    ATS_FAULT_FAMILY_DGP_MAINS = 0,
    ATS_FAULT_FAMILY_DGP_BATTERY_LOW,
    ATS_FAULT_FAMILY_DGP_BATTERY_MISSING,
    ATS_FAULT_FAMILY_DGP_FUSE,
    ATS_FAULT_FAMILY_DGP_TAMPER,
    ATS_FAULT_FAMILY_HLL_MAINS,
    ATS_FAULT_FAMILY_HLL_BATTERY_LOW,
    ATS_FAULT_FAMILY_HLL_FUSE,
    ATS_FAULT_FAMILY_HLL_TAMPER,
    ATS_FAULT_FAMILY_RAS_TAMPER,
    ATS_FAULT_FAMILY_RAS_OFFLINE,
    ATS_FAULT_FAMILY_COUNT
} ats_fault_family_t;

/* Stable short name used in MQTT topics and unique_ids -- never NULL for a
 * valid family_id. */
const char *ats_fault_family_name(ats_fault_family_t family);

/* HA binary_sensor device_class for this family ("problem", "battery",
 * "tamper", "connectivity"). Never NULL. */
const char *ats_fault_family_device_class(ats_fault_family_t family);

/* True for ATS_FAULT_FAMILY_OFFLINE only: this family's HA entity reads ON
 * when the device is doing fine (present/online), the opposite sense of
 * every other family (ON = problem). Callers building the retained state
 * payload must flip is_on accordingly. */
bool ats_fault_family_is_inverted(ats_fault_family_t family);

/* Looks up `code` in the curated fault table. Returns false (outputs
 * untouched) if `code` is not one half of a known fault/restore pair.
 * On true: *family_out is the family, *is_restore_out is true if `code` is
 * the restore half (clears the fault) and false if it is the fault half
 * (raises it). */
bool ats_fault_vocab_lookup(uint16_t code, ats_fault_family_t *family_out, bool *is_restore_out);

#ifdef __cplusplus
}
#endif
