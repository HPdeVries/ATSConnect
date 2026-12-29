#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "event_vocab.h"
#include "notify_rules.h"

static void test_defaults(void)
{
    ats_notify_rule_t r;
    ats_notify_rule_defaults(&r);
    assert(!r.enabled);
    assert(strcmp(r.method, "POST") == 0);
    assert(r.live_only);
    assert(r.body_type == ATS_NOTIFY_BODY_JSON);
    for (int i = 0; i < ATS_NOTIFY_MAX_MATCH_CODES; i++) {
        assert(r.match_codes[i] == 0xFFFF);
    }

    /* changed 2026-08-14: this is a BLANK rule now, not the
     * pre-filled "ATS Connect service" one. The empty URL is the load-
     * bearing part -- it is what makes a rule that gets enabled by
     * accident a no-op instead of a delivery to an endpoint the customer
     * never chose. Assert the absence explicitly so re-adding a default
     * endpoint here fails a test rather than shipping quietly. */
    assert(r.url[0] == '\0');
    assert(r.name[0] == '\0');
    assert(r.auth_type == ATS_NOTIFY_AUTH_NONE);
    assert(r.auth_token[0] == '\0');
    printf("ok defaults (blank rule, no shipped endpoint)\n");
}

static uint8_t class_bit_for_name(const char *cls)
{
    if (strcmp(cls, "alarm") == 0)   return ATS_NOTIFY_CLASS_ALARM;
    if (strcmp(cls, "tamper") == 0)  return ATS_NOTIFY_CLASS_TAMPER;
    if (strcmp(cls, "arm") == 0)     return ATS_NOTIFY_CLASS_ARM;
    if (strcmp(cls, "disarm") == 0)  return ATS_NOTIFY_CLASS_DISARM;
    if (strcmp(cls, "trouble") == 0) return ATS_NOTIFY_CLASS_TROUBLE;
    if (strcmp(cls, "access") == 0)  return ATS_NOTIFY_CLASS_ACCESS;
    if (strcmp(cls, "system") == 0)  return ATS_NOTIFY_CLASS_SYSTEM;
    return 0;
}

static void test_classify(void)
{
    assert(ats_notify_classify(0x000B) & ATS_NOTIFY_CLASS_ARM);
    assert(ats_notify_classify(0x000C) & ATS_NOTIFY_CLASS_DISARM);
    assert(ats_notify_classify(0x0000) & ATS_NOTIFY_CLASS_ALARM);
    assert(ats_notify_classify(0x001B) & ATS_NOTIFY_CLASS_TAMPER);
    assert(ats_notify_classify(0x0013) & ATS_NOTIFY_CLASS_TROUBLE);
    assert(ats_notify_classify(0x0008) & ATS_NOTIFY_CLASS_ACCESS);
    /* ALL is always set, regardless of anything else */
    assert(ats_notify_classify(0x9999) & ATS_NOTIFY_CLASS_ALL);

    /* A restore keeps its parent event's class -- event_vocab.h's own
     * documented rule, "so a rule filtering on class also sees the clear".
     * This assertion used to be the opposite, encoding the keyword
     * fallback's behaviour (it suppresses anything matching "-restore") as
     * if it were intended: an alarm rule fired on the alarm and stayed
     * silent on the all-clear. */
    assert(ats_notify_classify(0x0002) & ATS_NOTIFY_CLASS_ALARM);

    /* A synthetic event has NO registry name -- publish_test_alarm_event()
     * (the status page's "Simulate alarm" button) and
     * publish_control_pin_event() both memset their event. Classifying by
     * name alone left these matching no class rule at all, so the one
     * button whose job is to prove the alert chain works could not fire an
     * alert. Both must classify off the code. */
    assert(ats_notify_classify(0x0000) & ATS_NOTIFY_CLASS_ALARM);
    assert(ats_notify_classify(0xF000) & ATS_NOTIFY_CLASS_ACCESS); /* control_pin_rejected */
    assert(ats_notify_classify(0xF001) & ATS_NOTIFY_CLASS_ACCESS); /* control_locked_out */

    /* The regression guard proper: for EVERY code the published vocabulary
     * curates, the notify class and the /event class must be the same
     * answer. This is what makes "one vocabulary" enforceable rather than a
     * comment -- adding an event_vocab.c entry with a class notify cannot
     * express would fail right here. */
    unsigned checked = 0;
    for (uint32_t code = 0; code <= 0xFFFF; code++) {
        const char *cls = ats_event_vocab_class((uint16_t)code);
        uint8_t want = class_bit_for_name(cls);
        if (want == 0) {
            continue; /* "other" -- the vocabulary has no opinion, see the fallback below */
        }
        uint8_t got = ats_notify_classify((uint16_t)code);
        assert((got & want) == want);
        assert((got & (uint8_t)~(want | ATS_NOTIFY_CLASS_ALL)) == 0); /* exactly one class, never two */
        checked++;
    }
    assert(checked > 100); /* the table is ~115 entries; guards against silently checking nothing */

    /* Codes without a published name can still carry a class. */
    assert(strcmp(ats_event_vocab_class(0x00C2), "other") == 0);
    assert(ats_notify_classify(0x00C2) & ATS_NOTIFY_CLASS_ALARM);

    printf("ok classify (%u vocabulary codes agree with /event's class)\n", checked);
}

static void test_matches_enabled_and_live_only(void)
{
    ats_notify_rule_t r;
    ats_notify_rule_defaults(&r);
    r.enabled = false;
    r.match_classes = ATS_NOTIFY_CLASS_ALARM;
    assert(!ats_notify_rule_matches(&r, 0x0000, true, -1)); /* disabled */

    r.enabled = true;
    assert(ats_notify_rule_matches(&r, 0x0000, true, -1));
    assert(!ats_notify_rule_matches(&r, 0x0000, false, -1)); /* backlog, live_only default true */

    r.live_only = false;
    assert(ats_notify_rule_matches(&r, 0x0000, false, -1)); /* explicit opt-in to backlog */
    printf("ok matches: enabled + live_only\n");
}

static void test_matches_classes_vs_codes(void)
{
    ats_notify_rule_t r;
    ats_notify_rule_defaults(&r);
    r.enabled = true;
    r.match_classes = ATS_NOTIFY_CLASS_ARM;

    assert(ats_notify_rule_matches(&r, 0x000B, true, -1));
    assert(!ats_notify_rule_matches(&r, 0x000C, true, -1)); /* wrong class */

    /* explicit codes override the class filter entirely */
    r.match_codes[0] = 0x000C;
    assert(ats_notify_rule_matches(&r, 0x000C, true, -1));
    assert(!ats_notify_rule_matches(&r, 0x000B, true, -1)); /* no longer matches on class */
    printf("ok matches: classes vs explicit codes\n");
}

static void test_matches_areas(void)
{
    ats_notify_rule_t r;
    ats_notify_rule_defaults(&r);
    r.enabled = true;
    r.match_classes = ATS_NOTIFY_CLASS_ALL;
    r.match_areas[0] = 2;

    assert(ats_notify_rule_matches(&r, 0x000B, true, 2));
    assert(!ats_notify_rule_matches(&r, 0x000B, true, 1)); /* wrong area */
    /* an unresolvable area (-1) bypasses the filter -- errs toward notifying */
    assert(ats_notify_rule_matches(&r, 0x0000, true, -1));
    printf("ok matches: area filter\n");
}

static void test_in_memory_store(void)
{
    ats_notify_rule_t rules[ATS_NOTIFY_MAX_RULES];
    for (int i = 0; i < 3; i++) {
        ats_notify_rule_defaults(&rules[i]);
        snprintf(rules[i].name, sizeof(rules[i].name), "rule %d", i);
    }
    ats_notify_rules_set_all(rules, 3);

    uint8_t count;
    const ats_notify_rule_t *got = ats_notify_rules_get_all(&count);
    assert(count == 3);
    assert(strcmp(got[0].name, "rule 0") == 0);
    assert(strcmp(got[2].name, "rule 2") == 0);

    /* count is capped, not overrun, on an oversized request */
    ats_notify_rules_set_all(rules, ATS_NOTIFY_MAX_RULES + 5);
    (void)ats_notify_rules_get_all(&count);
    assert(count == ATS_NOTIFY_MAX_RULES);
    printf("ok in-memory store\n");
}

/* A disarm during an alarm (0x4D) must never fire an alarm rule. */
static void test_alternate_arm_disarm_codes_classify_by_class_not_name(void)
{
    static const struct { uint16_t code; uint8_t want; } cases[] = {
        { 0x004D, ATS_NOTIFY_CLASS_DISARM },
        { 0x004F, ATS_NOTIFY_CLASS_DISARM },
        { 0x00D8, ATS_NOTIFY_CLASS_DISARM },
        { 0x004E, ATS_NOTIFY_CLASS_ARM },
        { 0x00D7, ATS_NOTIFY_CLASS_ARM },
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint8_t got = ats_notify_classify(cases[i].code);
        assert((got & cases[i].want) != 0);
        /* And specifically NOT alarm -- that is the regression. */
        assert((got & ATS_NOTIFY_CLASS_ALARM) == 0);
    }
    printf("ok alternate arm/disarm codes classify by class\n");
}

int main(void)
{
    test_defaults();
    test_classify();
    test_alternate_arm_disarm_codes_classify_by_class_not_name();
    test_matches_enabled_and_live_only();
    test_matches_classes_vs_codes();
    test_matches_areas();
    test_in_memory_store();
    printf("all tests passed\n");
    return 0;
}
