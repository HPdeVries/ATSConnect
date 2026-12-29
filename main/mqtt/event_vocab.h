#pragma once

/* The published event vocabulary: a stable name and one of seven classes for
 * each event code that means something to a user. Everything else is
 * published as "other". Documented in docs/MQTT.md section 4.4.
 *
 * Portable C, no ESP-IDF dependency, host-testable. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Never NULL. "other" for any DATA1 code not in the curated table:
 * "still with its timestamp, area, zone
 * and user, so nothing is hidden from you -- it simply is not given a name
 * we are prepared to guarantee." */
const char *ats_event_vocab_name(uint16_t code);

/* One of "alarm", "tamper", "arm", "disarm", "trouble", "access", "system"
 * -- the design's class table -- or "other" alongside
 * an "other" name. Never NULL. A restore/clear event shares its trigger
 * event's class (documented judgement call, event_vocab.c's own comment):
 * the design notes says "every fault has a matching restore event... so an
 * automation can clear itself", which only works if a client already
 * filtering on class also sees the clear. */
const char *ats_event_vocab_class(uint16_t code);

/* the design's class filter -- true for class "alarm"/"arm"/
 * "disarm"/"tamper", plus "zone_bypassed"/"zone_unbypassed" by name (class
 * "trouble", carved out explicitly: a bypassed zone is a deliberate act,
 * not a fault). False for "other" and every code not in the table. This is
 * what decides whether an event reaches atsc/<id>/event/important; kept
 * here rather than in mqtt_publish.c so the filter and the vocabulary it
 * filters can never drift apart. */
bool ats_event_vocab_is_important(uint16_t code);

/* Writes up to `out_cap` pointers (into this table's own static storage,
 * never freed) to the deduplicated set of names ats_event_vocab_is_important()
 * accepts, and returns the count written. This is the design notes requirement --
 * the important-event entity's `event_types` array must be generated from
 * this table, not hand-copied, so an added/renamed vocabulary entry can
 * never leave discovery silently stale. */
size_t ats_event_vocab_important_names(const char **out, size_t out_cap);

#ifdef __cplusplus
}
#endif
