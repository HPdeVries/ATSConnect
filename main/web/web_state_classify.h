#pragma once

/* Pure classification logic for the live status page
 *  -- factored out of web_api.c specifically so it can
 * be host-tested (test/host/test_web_state.c): web_api.c itself depends on
 * esp_http_server.h and has no host stub, but the judgement calls in it
 * ("what does this age/source pair mean to a customer") are ordinary
 * portable logic with no ESP-IDF dependency at all.
 *
 * Portable C, no ESP-IDF dependency, host-testable.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What last substantiated a row's runtime fields -- mirrors
 * model/panel_model.h's ats_model_source_t, but is web/'s own copy rather
 * than a dependency on model/ (the row-copy provider in web_api.h already
 * flattens the model into these plain structs precisely to keep web/ free
 * of any model/ knowledge -- see web_api.h's own header comment). */
typedef enum {
    ATS_WEB_SOURCE_NONE = 0,
    ATS_WEB_SOURCE_POLL,
    ATS_WEB_SOURCE_EVENT,
} ats_web_source_t;

/* the design's `source` vocabulary for the JSON/HTML Freshness column: "event",
 * "poll", "seed" or "none". "seed" is exactly a POLL-sourced value with no
 * periodic re-poll configured for this kind (zone or area) -- with the
 * interval at 0 there will never be a second poll to tell the one-time
 * startup seed apart from an ordinary re-poll, so the model itself doesn't
 * need to track that distinction (see panel_model.h's own ats_model_source_t
 * comment); it only becomes meaningful here, combined with the config. */
const char *ats_web_classify_source(ats_web_source_t source, bool poll_interval_configured);

/* item 3: true once `age_s` exceeds `stale_after_s`, or the value was
 * never substantiated at all (age_s < 0, ats_web_classify_source's NONE
 * case). A stale row's State column must render `unknown`, not whatever
 * value happens to still be sitting in the model. */
bool ats_web_is_stale(int64_t age_s, int64_t stale_after_s);

/* Formats a *duration* (not an age) as `<d>d hh:mm:ss`, dropping the day part
 * entirely below 24 h: "04:05:06", "3d 04:05:06". Returns the length written.
 *
 * For the two values on the status page that are genuinely elapsed time --
 * how long the panel link has been in its current state, and device uptime.
 * Deliberately NOT used for the "N ago" freshness values (zone/area age, last
 * heard from panel, last clock sync): those are usually seconds old, where
 * "12s ago" reads better than "00:00:12 ago", and fmtAge() in the status
 * page's own script already handles them.
 *
 * Negative input clamps to zero -- callers pass values derived from clock
 * arithmetic that can briefly go negative around a time sync, and a duration
 * of "-1d 23:59:59" is never the useful thing to show. Needs 32 bytes to be
 * safe for any int64 (a duration of years still fits). */
size_t ats_web_format_duration(int64_t seconds, char *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
