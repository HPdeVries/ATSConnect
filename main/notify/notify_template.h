#pragma once

/* {{var}} substitution for notification rule URLs and bodies.
 * Portable C, no ESP-IDF dependency, host-testable.
 *
 * Two escaping modes for substituted *values* -- the template's own literal
 * characters (braces, quotes, `&`/`=` the user wrote themselves) are NEVER
 * touched by either mode, only the text a {{var}} expands to:
 *   - ATS_NOTIFY_ESCAPE_JSON shares json_build.c's escaper (already a
 *     dependency of mqtt/) so a zone name with a quote can't break a JSON
 *     body. Used for the body when the rule's Content-Type is JSON.
 *   - ATS_NOTIFY_ESCAPE_URL percent-encodes (RFC 3986 "unreserved" chars
 *     pass through, everything else becomes %XX) so a zone name with a
 *     space or `&` can't break a URL query string or a form-urlencoded
 *     body. Used for the URL always (added 2026-08-14 -- a URL is a URL
 *     regardless of what's behind it), and for the body when the rule's
 *     Content-Type is form-urlencoded.
 */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Every field is a plain string -- callers format numbers themselves
 * (main.c already has the pieces: event decode, model lookups, s_cfg).
 * A NULL field renders as "" per the design notes ("unknown variables render as
 * empty string"); the same applies to a variable name not in this table at
 * all. */
typedef struct {
    const char *device_id;
    const char *device_name;
    const char *ts;             /* "2026-08-12T13:45:58", panel clock */
    const char *ts_epoch;       /* decimal seconds, as a string */
    const char *event_name;     /* the product vocabulary, e.g. "area_armed" -- event_vocab.h */
    const char *event_class;
    const char *area;           /* "2" */
    const char *area_id;        /* "area_2" */
    const char *area_name;
    const char *zone;           /* "13" */
    const char *zone_id;        /* "zone_13" */
    const char *zone_name;
    const char *user;           /* "1" */
    const char *user_id;        /* "user_1" */
    const char *user_name;
    const char *panel_firmware;
} ats_notify_template_vars_t;

typedef enum {
    ATS_NOTIFY_ESCAPE_JSON = 0,
    ATS_NOTIFY_ESCAPE_URL,
} ats_notify_escape_t;

/* Renders `tmpl` into `out` (always NUL-terminated, truncated if it doesn't
 * fit `out_cap`). An unterminated "{{" (no matching "}}") is copied through
 * literally rather than treated as a token. `escape_mode` governs only how
 * substituted *values* are escaped, per this header's own doc comment. */
void ats_notify_template_render(const char *tmpl, const ats_notify_template_vars_t *vars,
                                 ats_notify_escape_t escape_mode, char *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
