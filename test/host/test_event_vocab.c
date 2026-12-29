/* event_vocab.c -- the product-owned event vocabulary.
 * Spot-checks representative rows from
 * every class bucket plus the judgement calls documented in event_vocab.c's
 * own top comment (fold-ins, the tamper-not-trouble exception for masking,
 * restore sharing its trigger's class) rather than re-listing all ~90 rows. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "event_vocab.h"

static void check(const char *label, uint16_t code, const char *expect_name, const char *expect_class)
{
    const char *name = ats_event_vocab_name(code);
    const char *cls = ats_event_vocab_class(code);
    if (strcmp(name, expect_name) != 0 || strcmp(cls, expect_class) != 0) {
        printf("FAIL %s: code 0x%04X -> name=\"%s\" class=\"%s\", want name=\"%s\" class=\"%s\"\n", label,
               code, name, cls, expect_name, expect_class);
        assert(0);
    }
    printf("ok %s\n", label);
}

int main(void)
{
    /* One representative per class, protocol codes already confirmed
     * elsewhere in this project. */
    check("zone_alarm", 0x0000, "zone_alarm", "alarm");
    check("area_armed", 0x000B, "area_armed", "arm");
    check("area_disarmed", 0x000C, "area_disarmed", "disarm");
    check("expander_tamper", 0x001B, "expander_tamper", "tamper");
    check("mains_fail", 0x0013, "mains_fail", "trouble");
    check("code_entered", 0x0008, "code_entered", "access");
    check("program_mode_entered", 0xFF27, "program_mode_entered", "system");

    /* Restore shares its trigger's class -- event_vocab.c's own documented
     * judgement call, not a separate "restore" bucket. */
    check("zone_alarm_restore shares alarm class", 0x0002, "zone_alarm_restore", "alarm");
    check("mains_fail_restore shares trouble class", 0x0014, "mains_fail_restore", "trouble");

    /* zone_masked is explicitly tamper, not trouble -- the design notes
     *  states this outright; easy to get wrong since "masking" sounds
     * like a health/trouble condition. */
    check("zone_masked is tamper, not trouble", 0x005B, "zone_masked", "tamper");
    check("zone_masked_restore is tamper, not trouble", 0x005C, "zone_masked_restore", "tamper");

    /* zone_bypassed/zone_unbypassed are trouble -- doc's own "bypassed
     * zones" example under the trouble row, not a separate "zones" class
     * (there is no 8th class). */
    check("zone_bypassed is trouble", 0x0006, "zone_bypassed", "trouble");
    check("zone_unbypassed is trouble", 0x0007, "zone_unbypassed", "trouble");

    /* Several internal codes fold into one product name -- confirmed real
     * hardware event first (the project notes 2026-08-14), then its less common
     * sibling codes. */
    check("management-software-connected -> service_connected", 0xFF48, "service_connected", "system");
    check("ats1806-hardware-fail folds into comms_fail", 0xFF4B, "comms_fail", "trouble");
    check("failure-to-communicate-fail also folds into comms_fail", 0xFF5E, "comms_fail", "trouble");
    check("confirmation-alarm -> confirmed_alarm", 0x0052, "confirmed_alarm", "alarm");
    check("confirm-system-alarm also folds into confirmed_alarm", 0x0059, "confirmed_alarm", "alarm");
    check("confirm-panic-alarm-zone is its own panic_alarm, not confirmed_alarm", 0x006A, "panic_alarm", "alarm");

    /* Two distinct internal duress mechanisms collapse to one concept. */
    check("duress-code-entered -> duress", 0x0009, "duress", "alarm");
    check("user-duress also folds into duress", 0x003F, "duress", "alarm");

    /* Escaped-code range (DATA1=0xFF prefix) works the
     * same as a plain code -- the vocab table is keyed on the full 16-bit
     * value panel_events.c already produces, not on DATA1 alone. */
    check("time-changed -> panel_clock_changed", 0xFF19, "panel_clock_changed", "system");

    /* Genuinely unmapped codes -- the vast majority of the 306-entry
     * internal registry -- fall back to "other"/"other",
 * never a guess. */
    check("unmapped plain code", 0x0022, "other", "other");   /* dgp-reserved-0 */
    check("unmapped escaped code", 0x9999, "other", "other"); /* not in the registry at all */
    check("unmapped high plain code", 0x00FE, "other", "other");

    /* piece 4: 0x96/0x97 (zone change-of-state,
     * print-unseals) are deliberately absent -- inventing zone_open/
     * zone_closed vocabulary names was considered and rejected, the zone's
     * own open/closed entity state already carries this. Must stay "other"/
     * "other" so main.c's /event, /alarm and /event/important paths (which
     * key off this table) never surface them even without its own explicit
     * code check. */
    check("zone change-of-state (open) stays unmapped", 0x0096, "other", "other");
    check("zone change-of-state (closed) stays unmapped", 0x0097, "other", "other");

    /* the design's importance filter -- alarm/arm/disarm/tamper by class, plus
     * bypass by name despite being class "trouble". */
    assert(ats_event_vocab_is_important(0x0000));  /* zone_alarm */
    assert(ats_event_vocab_is_important(0x0002));  /* zone_alarm_restore -- restore shares trigger's class */
    assert(ats_event_vocab_is_important(0x000B));  /* area_armed */
    assert(ats_event_vocab_is_important(0x000C));  /* area_disarmed */
    assert(ats_event_vocab_is_important(0x001B));  /* expander_tamper */
    assert(ats_event_vocab_is_important(0x0006));  /* zone_bypassed -- class "trouble", important by name */
    assert(ats_event_vocab_is_important(0x0007));  /* zone_unbypassed */
    assert(!ats_event_vocab_is_important(0x0013)); /* mains_fail -- trouble, not bypass, excluded */
    assert(!ats_event_vocab_is_important(0x0008)); /* code_entered -- access, excluded */
    assert(!ats_event_vocab_is_important(0xFF27)); /* program_mode_entered -- system, excluded */
    assert(!ats_event_vocab_is_important(0x9999)); /* unmapped -- "other" is never important */
    assert(!ats_event_vocab_is_important(0x0096)); /* zone change-of-state (open) -- never important */
    assert(!ats_event_vocab_is_important(0x0097)); /* zone change-of-state (closed) -- never important */
    /* device-origin, class "access" -- excluded from
     * "important" same as any other access-class code. */
    assert(!ats_event_vocab_is_important(0xF000)); /* control_pin_rejected */
    assert(!ats_event_vocab_is_important(0xF001)); /* control_locked_out */
    assert(strcmp(ats_event_vocab_name(0xF000), "control_pin_rejected") == 0);
    assert(strcmp(ats_event_vocab_class(0xF000), "access") == 0);
    assert(strcmp(ats_event_vocab_name(0xF001), "control_locked_out") == 0);
    assert(strcmp(ats_event_vocab_class(0xF001), "access") == 0);
    printf("ok is_important filter\n");

    /* event_types must be generated, deduplicated, from this same
     * table -- not hand-copied. Several codes fold into the same name
     * (e.g. two duress mechanisms -> "duress"); the generated list must
     * not repeat it. */
    const char *names[64];
    size_t      n = ats_event_vocab_important_names(names, sizeof(names) / sizeof(names[0]));
    assert(n > 0);
    bool   saw_zone_alarm = false, saw_duress = false;
    size_t duress_count = 0;
    for (size_t i = 0; i < n; i++) {
        if (strcmp(names[i], "zone_alarm") == 0) {
            saw_zone_alarm = true;
        }
        if (strcmp(names[i], "duress") == 0) {
            saw_duress = true;
            duress_count++;
        }
        /* Nothing excluded by the filter should ever appear here. */
        assert(strcmp(names[i], "mains_fail") != 0);
        assert(strcmp(names[i], "code_entered") != 0);
        assert(strcmp(names[i], "other") != 0);
    }
    assert(saw_zone_alarm);
    assert(saw_duress);
    assert(duress_count == 1); /* 0x0009 and 0x003F both fold into "duress" -- must appear once, not twice */
    printf("ok important_names is generated and deduplicated\n");

    /* Truncates rather than overflowing a small caller buffer. */
    const char *small[2];
    size_t      small_n = ats_event_vocab_important_names(small, 2);
    assert(small_n == 2);
    printf("ok important_names respects out_cap\n");

    printf("all tests passed\n");
    return 0;
}
