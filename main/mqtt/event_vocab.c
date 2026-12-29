#include "event_vocab.h"

#include <stddef.h>
#include <string.h>

/* Several names are deliberately fed by more than one code, where different
 * hardware reports the same condition. Each case is noted below.
 *
 * Class assignment follows the design's class-table
 * row descriptions directly:
 *   alarm   -- intrusion, panic, duress, emergency
 *   tamper  -- interference with a detector, keypad, expander or user token
 *   arm/disarm -- the system being set/unset
 *   trouble -- not working / not protecting: power, battery, wireless,
 *              bypassed zones (doc's own wording -- this is why
 *              zone_bypassed/zone_unbypassed classify as trouble, not a
 *              separate "zones" bucket that doesn't exist in the 7-value
 *              scheme)
 *   access  -- codes, cards, doors
 *   system  -- housekeeping: restarts, programming mode, service
 *              connections, clock changes
 *
 * Restore/clear events share their trigger's class rather than getting a
 * class of their own -- there is no 8th "restore" class in the doc, and
 * the design notes explains why: "every fault has a matching restore event... so an
 * automation can clear itself rather than latching until someone
 * notices", which only works if an automation already filtering on class
 * also receives the clear. One visible consequence, called out the project notes
 *  rather than left implicit: main.c's `/alarm` topic republishes
 * anything of class "alarm", so an alarm's own restore and a cancelled
 * alarm now also appear there, not just the trigger -- previously the
 * alarm/restore split lived in a different, narrower classifier where
 * "restore" was its own bucket that never reached `/alarm` at all.
 */

typedef struct {
    uint16_t    code;
    const char *name;
    const char *event_class;
} ats_event_vocab_entry_t;

static const ats_event_vocab_entry_t kVocab[] = {
    /* -- Alarm -- */
    { 0x0000, "zone_alarm", "alarm" },
    { 0x0002, "zone_alarm_restore", "alarm" },
    { 0x0004, "zone_arm_fault", "alarm" },
    { 0x0005, "zone_arm_fault_restore", "alarm" },
    /* "confirmation-alarm" (dual-knock) and "confirm-system-alarm" are
     * both a general two-detector confirmation, not tied to one zone type
     * -- folded into the same product name. "confirm-panic-alarm-zone" is
     * specifically panic confirmation and gets its own name below instead. */
    { 0x0052, "confirmed_alarm", "alarm" },
    { 0x0053, "confirmed_alarm_restore", "alarm" },
    { 0x0059, "confirmed_alarm", "alarm" },
    { 0x005A, "confirmed_alarm_restore", "alarm" },
    { 0x006A, "panic_alarm", "alarm" },
    { 0x006B, "panic_alarm_restore", "alarm" },
    /* Two distinct internal duress mechanisms (a duress code entered at a
     * keypad vs. a dedicated duress input) collapse to one product concept
     * -- a customer doesn't need to know which. */
    { 0x0009, "duress", "alarm" },
    { 0x000A, "duress_restore", "alarm" },
    { 0x003F, "duress", "alarm" },
    { 0x0040, "duress_restore", "alarm" },
    { 0xFF06, "emergency_alarm", "alarm" },
    { 0x0050, "alarm_cancelled", "alarm" },

    /* -- Arming -- */
    { 0x000B, "area_armed", "arm" },
    { 0x000C, "area_disarmed", "disarm" },
    /* The panel does not use 0x0B/0x0C for every arm and disarm, and leaving
     * these five uncurated was not merely untidy -- the notify fallback reads
     * the vendor NAME, and 0x4D's name contains "alarm", so disarming DURING
     * an alarm classified as class `alarm` and fired the customer's alarm
     * rules. A disarm that pages you saying "alarm" is the worst possible
     * false positive in this product. The other four matched no keyword at
     * all and reached no class rule, so a scheduled arm or disarm was
     * invisible to notifications. This is the file the project's own rule
     * points at: curate the code here, never grow the keyword list. */
    { 0x004D, "area_disarmed_after_alarm", "disarm" },
    { 0x004E, "area_armed_schedule", "arm" },
    { 0x004F, "area_disarmed_schedule", "disarm" },
    { 0x00D7, "area_armed_in_exit_time", "arm" },
    { 0x00D8, "area_disarmed_in_exit_time", "disarm" },
    { 0x005F, "area_part_armed", "arm" },
    { 0xFF5D, "area_entry_delay", "arm" },
    { 0x0051, "exit_fault", "trouble" },

    /* -- Zones -- */
    { 0x0006, "zone_bypassed", "trouble" },
    { 0x0007, "zone_unbypassed", "trouble" },
    { 0x0001, "zone_fault", "trouble" },
    { 0x0003, "zone_fault_restore", "trouble" },
    /* "zone_masked is classed as tamper, not trouble" -- explicit,
     * not a judgement call. "input-mask"/"input-mask-restore" is the same
     * masking concept reported for a DGP input rather than a zone. */
    { 0x005B, "zone_masked", "tamper" },
    { 0x005C, "zone_masked_restore", "tamper" },
    { 0x0062, "zone_masked", "tamper" },
    { 0x0063, "zone_masked_restore", "tamper" },

    /* -- Tamper -- expander/keypad/user, per the doc's own three buckets */
    { 0x001B, "expander_tamper", "tamper" }, /* dgp-tamper */
    { 0x001C, "expander_tamper_restore", "tamper" },
    { 0x00B7, "expander_tamper", "tamper" }, /* hll-tamper -- another expander family */
    { 0x00B6, "expander_tamper_restore", "tamper" },
    { 0x002B, "keypad_tamper", "tamper" }, /* ras-tamper */
    { 0x002C, "keypad_tamper_restore", "tamper" },
    { 0x0041, "user_tamper", "tamper" },
    { 0x0042, "user_tamper_restore", "tamper" },

    /* -- Detector health -- */
    { 0x0049, "detector_low_battery", "trouble" },
    { 0x004A, "detector_low_battery_restore", "trouble" },
    { 0x0045, "detector_dirty", "trouble" },
    { 0x0046, "detector_dirty_restore", "trouble" },
    { 0x0047, "detector_supervision_fail", "trouble" },
    { 0x0048, "detector_supervision_fail_restore", "trouble" },
    { 0x005D, "detector_supervision_fail", "trouble" }, /* short-supervision -- same concept, different mechanism */
    { 0x005E, "detector_supervision_fail_restore", "trouble" },
    { 0x0055, "rf_jamming", "trouble" },
    { 0x0056, "rf_jamming_restore", "trouble" },

    /* -- System health -- */
    { 0x0013, "mains_fail", "trouble" },
    { 0x0014, "mains_fail_restore", "trouble" },
    { 0x00BB, "mains_fail", "trouble" }, /* hll-mains-fail */
    { 0x00BA, "mains_fail_restore", "trouble" },
    { 0x0015, "battery_low", "trouble" },
    { 0x0016, "battery_low_restore", "trouble" },
    { 0x0066, "battery_low", "trouble" }, /* dgp-batt-missing */
    { 0x0067, "battery_low_restore", "trouble" },
    { 0x00B5, "battery_low", "trouble" }, /* hll-low-bat */
    { 0x00B4, "battery_low_restore", "trouble" },
    { 0x0017, "fuse_fail", "trouble" },
    { 0x0018, "fuse_fail_restore", "trouble" },
    { 0x00B9, "fuse_fail", "trouble" }, /* hll-fuse-fail */
    { 0x00B8, "fuse_fail_restore", "trouble" },
    { 0x0019, "siren_fault", "trouble" },
    { 0x001A, "siren_fault_restore", "trouble" },
    { 0x0068, "power_supply_fault", "trouble" },
    { 0x0069, "power_supply_fault_restore", "trouble" },
    { 0x000F, "expander_offline", "trouble" },
    { 0x0010, "expander_online", "trouble" },
    { 0x00B0, "expander_offline", "trouble" }, /* hll-offline */
    { 0x00B1, "expander_online", "trouble" },
    { 0x000D, "keypad_offline", "trouble" },
    { 0x000E, "keypad_online", "trouble" },
    { 0xFF21, "phone_line_fault", "trouble" },
    { 0xFF22, "phone_line_fault_restore", "trouble" },
    /* "failure-to-communicate" is the literal match for comms_fail.
     * ats1806-hardware-fail/-restore and ats1806-link-fail/-restore are
     * folded in too -- ATS Connect targets panels WITHOUT an ATS1806
     * (the project notes), but an installer's Titan/management session can still
     * produce these on a panel that happens to have one, and "the link to
     * your alarm reporting hardware isn't working" is the accurate
     * customer-facing description either way. */
    { 0xFF5E, "comms_fail", "trouble" },
    { 0xFF5F, "comms_fail_restore", "trouble" },
    { 0xFF4B, "comms_fail", "trouble" },
    { 0xFF4C, "comms_fail_restore", "trouble" },
    { 0xFF4D, "comms_fail", "trouble" },
    { 0xFF4E, "comms_fail_restore", "trouble" },

    /* -- Access -- */
    { 0x0008, "code_entered", "access" },
    /* Every access-granted-* / access-denied-* variant (region, in, out,
     * floor, job start/stop, request-to-exit / invalid code, void, invalid
     * door, invalid time zone, areas armed, passback, invalid PIN, two
     * cards) collapses to the one granted/denied pair -- the doc's list has
     * no sub-variants, and a customer doesn't need the door-controller
     * internals to act on "someone got in" vs. "someone was refused". */
    { 0x0092, "access_granted", "access" },
    { 0x008E, "access_granted", "access" },
    { 0x0093, "access_granted", "access" },
    { 0x0094, "access_granted", "access" },
    { 0x0095, "access_granted", "access" },
    { 0x0099, "access_granted", "access" },
    { 0x009B, "access_granted", "access" },
    { 0x009C, "access_granted", "access" },
    { 0x009D, "access_granted", "access" },
    { 0x008A, "access_denied", "access" },
    { 0x008B, "access_denied", "access" },
    { 0x008C, "access_denied", "access" },
    { 0x008D, "access_denied", "access" },
    { 0x008F, "access_denied", "access" },
    { 0x0090, "access_denied", "access" },
    { 0x0091, "access_denied", "access" },
    { 0x0098, "access_denied", "access" },
    { 0x009A, "access_denied", "access" },
    { 0x00E1, "access_denied", "access" },
    { 0x00A7, "door_forced", "access" },
    { 0x00A8, "door_forced_restore", "access" },
    { 0x00A9, "door_open_too_long", "access" },
    { 0x00AA, "door_open_too_long_restore", "access" },

    /* -- System -- */
    { 0xFF04, "panel_restart", "system" }, /* the panel's own CPU, not a DGP/RAS module -- those aren't mapped, see below */
    { 0xFF27, "program_mode_entered", "system" },
    { 0xFF28, "program_mode_exited", "system" },
    { 0xFF59, "walk_test_started", "system" },
    { 0xFF62, "walk_test_started", "system" },
    { 0xFF5B, "walk_test_completed", "system" },
    { 0xFF64, "walk_test_completed", "system" },
    { 0xFF19, "panel_clock_changed", "system" },
    /* Confirmed live on real hardware, 2026-08-14 (the project notes) -- an
     * installer's Titan/management session connecting/disconnecting. */
    { 0xFF48, "service_connected", "system" },
    { 0xFF49, "service_disconnected", "system" },

    /* -- Device-origin -- synthetic codes, never
     * seen from the panel. A real code is either a raw DATA1 byte
     * (0x0000-0x00FE, DATA1's range excluding the 0xFF escape marker) or,
     * escaped, 0xFF00|DATA2 (0xFF00-0xFFFF) -- 0x0100-0xFEFF is
     * unreachable from real wire data, so these two live safely inside it.
     * control_auth.c/main.c is the only producer, always with
     * ts_source:"device" (mqtt_publish.c's ats_mqtt_event_payload()). */
    { 0xF000, "control_pin_rejected", "access" },
    { 0xF001, "control_locked_out", "access" },
    { 0xF002, "control_area_not_permitted", "access" }, /* right PIN, area not in that user's mask */
};
#define VOCAB_COUNT (sizeof(kVocab) / sizeof(kVocab[0]))

static const ats_event_vocab_entry_t *find(uint16_t code)
{
    for (size_t i = 0; i < VOCAB_COUNT; i++) {
        if (kVocab[i].code == code) {
            return &kVocab[i];
        }
    }
    return NULL;
}

const char *ats_event_vocab_name(uint16_t code)
{
    const ats_event_vocab_entry_t *e = find(code);
    return e ? e->name : "other";
}

const char *ats_event_vocab_class(uint16_t code)
{
    const ats_event_vocab_entry_t *e = find(code);
    return e ? e->event_class : "other";
}

/* alarm/arm/disarm/tamper by class, plus bypass by
 * name -- there is no "bypass" class (the 7-value enum is full, this
 * file's own top comment), so the name check is the only way to reach it. */
static bool is_important_class(const char *event_class)
{
    return strcmp(event_class, "alarm") == 0 || strcmp(event_class, "arm") == 0 ||
           strcmp(event_class, "disarm") == 0 || strcmp(event_class, "tamper") == 0;
}

static bool is_important_entry(const ats_event_vocab_entry_t *e)
{
    return is_important_class(e->event_class) || strcmp(e->name, "zone_bypassed") == 0 ||
           strcmp(e->name, "zone_unbypassed") == 0;
}

bool ats_event_vocab_is_important(uint16_t code)
{
    const ats_event_vocab_entry_t *e = find(code);
    return e && is_important_entry(e);
}

size_t ats_event_vocab_important_names(const char **out, size_t out_cap)
{
    size_t n = 0;
    for (size_t i = 0; i < VOCAB_COUNT && n < out_cap; i++) {
        if (!is_important_entry(&kVocab[i])) {
            continue;
        }
        bool dup = false;
        for (size_t j = 0; j < n; j++) {
            if (strcmp(out[j], kVocab[i].name) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            out[n++] = kVocab[i].name;
        }
    }
    return n;
}
