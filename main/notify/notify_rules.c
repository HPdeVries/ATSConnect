#include "notify_rules.h"

#include <string.h>

/* mqtt/event_vocab.h from notify/ is deliberate, and is the whole point of
 * the 2026-08-20 fix below: event_vocab.c is the ONE place this product
 * decides what an event is (published name + class,
 * the design's own table). It lives under mqtt/ for
 * historical reasons -- it is a product vocabulary, not an MQTT detail, and
 * notify rules must route on the same answer the /event topic publishes,
 * not on a second opinion of their own. Portable C either way, so the host
 * tests link it without trouble. */
#include "event_vocab.h"

#define MATCH_CODE_UNUSED 0xFFFFu

/* A *blank* rule, ready for the customer to fill in -- not a shipped,
 * pre-pointed one.
 *
 * `url`, `name` and the auth fields are deliberately left empty -- an
 * empty URL is what makes an accidentally-enabled rule a no-op rather
 * than a delivery somewhere unintended. The non-empty values below are
 * only the ones with no sensible "unset": the match-code sentinel, and
 * the retry/method/body-type defaults a customer would otherwise have to
 * re-type on every rule. */
void ats_notify_rule_defaults(ats_notify_rule_t *rule)
{
    memset(rule, 0, sizeof(*rule));
    rule->enabled = false;

    rule->match_classes = ATS_NOTIFY_CLASS_ALARM | ATS_NOTIFY_CLASS_TAMPER;
    for (int i = 0; i < ATS_NOTIFY_MAX_MATCH_CODES; i++) {
        rule->match_codes[i] = MATCH_CODE_UNUSED;
    }
    rule->live_only = true;

    strlcpy(rule->method, "POST", sizeof(rule->method));
    rule->auth_type = ATS_NOTIFY_AUTH_NONE;

    rule->body_type = ATS_NOTIFY_BODY_JSON;
    strlcpy(rule->body,
            "{\"device\":\"{{device_id}}\",\"ts\":\"{{ts}}\",\"event\":\"{{event_name}}\","
            "\"class\":\"{{event_class}}\",\"area\":\"{{area_name}}\",\"zone\":\"{{zone_name}}\"}",
            sizeof(rule->body));

    rule->retry_count = 3;
    rule->retry_backoff_ms = 2000;
}

/* event_vocab.c's published class string -> this module's class bit. 0 for
 * "other" (the vocabulary has no opinion about this code) and for anything
 * unrecognised, which selects the table below. */
static uint8_t class_bit_for(const char *cls)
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

/* Codes the published vocabulary does not name but that should still reach a
 * rule filtering on class. They appear on MQTT as "other". If one matters
 * enough to be visible, move it to event_vocab.c instead. */
static const struct {
    uint16_t code;
    uint8_t  event_class;
} kUnnamedClasses[] = {
    { 0x001D, ATS_NOTIFY_CLASS_TROUBLE },
    { 0x001E, ATS_NOTIFY_CLASS_TROUBLE },
    { 0x001F, ATS_NOTIFY_CLASS_TROUBLE },
    { 0x0020, ATS_NOTIFY_CLASS_TROUBLE },
    { 0x0021, ATS_NOTIFY_CLASS_SYSTEM },
    { 0x0025, ATS_NOTIFY_CLASS_SYSTEM },
    { 0x002F, ATS_NOTIFY_CLASS_SYSTEM },
    { 0x0033, ATS_NOTIFY_CLASS_SYSTEM },
    { 0x0043, ATS_NOTIFY_CLASS_TROUBLE },
    { 0x0044, ATS_NOTIFY_CLASS_TROUBLE },
    { 0x0057, ATS_NOTIFY_CLASS_SYSTEM },
    { 0x0058, ATS_NOTIFY_CLASS_SYSTEM },
    { 0x0064, ATS_NOTIFY_CLASS_TROUBLE },
    { 0x0065, ATS_NOTIFY_CLASS_TROUBLE },
    { 0x009E, ATS_NOTIFY_CLASS_ALARM },
    { 0x00C2, ATS_NOTIFY_CLASS_ALARM },
    { 0x00D3, ATS_NOTIFY_CLASS_ALARM },
    { 0x00D5, ATS_NOTIFY_CLASS_ALARM },
    { 0x00DB, ATS_NOTIFY_CLASS_ACCESS },
    { 0x00E2, ATS_NOTIFY_CLASS_TROUBLE },
    { 0x00FE, ATS_NOTIFY_CLASS_TROUBLE },
    { 0xFF0B, ATS_NOTIFY_CLASS_TROUBLE },
    { 0xFF0F, ATS_NOTIFY_CLASS_TROUBLE },
    { 0xFF11, ATS_NOTIFY_CLASS_ALARM },
    { 0xFF2B, ATS_NOTIFY_CLASS_TROUBLE },
    { 0xFF2D, ATS_NOTIFY_CLASS_TROUBLE },
    { 0xFF2F, ATS_NOTIFY_CLASS_TROUBLE },
    { 0xFF39, ATS_NOTIFY_CLASS_TROUBLE },
    { 0xFF3A, ATS_NOTIFY_CLASS_TROUBLE },
    { 0xFF3C, ATS_NOTIFY_CLASS_TROUBLE },
    { 0xFF3E, ATS_NOTIFY_CLASS_TROUBLE },
    { 0xFF44, ATS_NOTIFY_CLASS_TROUBLE },
    { 0xFF4F, ATS_NOTIFY_CLASS_TROUBLE },
    { 0xFF54, ATS_NOTIFY_CLASS_TAMPER },
    { 0xFF55, ATS_NOTIFY_CLASS_TAMPER },
    { 0xFF56, ATS_NOTIFY_CLASS_TAMPER },
    { 0xFF57, ATS_NOTIFY_CLASS_TAMPER },
    { 0xFF5A, ATS_NOTIFY_CLASS_TROUBLE },
    { 0xFF63, ATS_NOTIFY_CLASS_TROUBLE },
};

uint8_t ats_notify_classify(uint16_t event_code)
{
    uint8_t bit = class_bit_for(ats_event_vocab_class(event_code));
    for (size_t i = 0; bit == 0 && i < sizeof(kUnnamedClasses) / sizeof(kUnnamedClasses[0]); i++) {
        if (kUnnamedClasses[i].code == event_code) {
            bit = kUnnamedClasses[i].event_class;
        }
    }
    return (uint8_t)(ATS_NOTIFY_CLASS_ALL | bit);
}

bool ats_notify_rule_matches(const ats_notify_rule_t *rule, uint16_t event_code,
                              bool is_live, int area_number)
{
    if (!rule->enabled) {
        return false;
    }
    if (rule->live_only && !is_live) {
        return false;
    }

    bool has_codes = false;
    for (int i = 0; i < ATS_NOTIFY_MAX_MATCH_CODES; i++) {
        if (rule->match_codes[i] != MATCH_CODE_UNUSED) {
            has_codes = true;
            break;
        }
    }

    if (has_codes) {
        bool code_ok = false;
        for (int i = 0; i < ATS_NOTIFY_MAX_MATCH_CODES; i++) {
            if (rule->match_codes[i] == event_code) {
                code_ok = true;
                break;
            }
        }
        if (!code_ok) {
            return false;
        }
    } else {
        uint8_t event_classes = ats_notify_classify(event_code);
        if ((rule->match_classes & event_classes) == 0) {
            return false;
        }
    }

    bool has_areas = false;
    for (int i = 0; i < ATS_NOTIFY_MAX_MATCH_AREAS; i++) {
        if (rule->match_areas[i] != 0) {
            has_areas = true;
            break;
        }
    }
    if (has_areas && area_number >= 0) {
        bool area_ok = false;
        for (int i = 0; i < ATS_NOTIFY_MAX_MATCH_AREAS; i++) {
            if (rule->match_areas[i] == (uint8_t)area_number) {
                area_ok = true;
                break;
            }
        }
        if (!area_ok) {
            return false;
        }
    }

    return true;
}

static ats_notify_rule_t s_rules[ATS_NOTIFY_MAX_RULES];
static uint8_t           s_rule_count;

void ats_notify_rules_set_all(const ats_notify_rule_t rules[ATS_NOTIFY_MAX_RULES], uint8_t count)
{
    if (count > ATS_NOTIFY_MAX_RULES) {
        count = ATS_NOTIFY_MAX_RULES;
    }
    memcpy(s_rules, rules, count * sizeof(ats_notify_rule_t));
    s_rule_count = count;
}

const ats_notify_rule_t *ats_notify_rules_get_all(uint8_t *count)
{
    *count = s_rule_count;
    return s_rules;
}

/* Deliberately NOT cleared between users: every caller memcpy()s the current
 * rule set over the whole prefix it is about to use, and a stale tail beyond
 * `count` is never read. Zeroing 7.2 KB on each of these would be the only
 * cost this shared buffer adds over the five it replaces. See the header. */
static ats_notify_rule_t s_scratch[ATS_NOTIFY_MAX_RULES];

ats_notify_rule_t *ats_notify_rules_scratch(void)
{
    return s_scratch;
}
