#pragma once

/* Notification rule model and matching. Portable C, no
 * ESP-IDF dependency, host-testable -- NVS persistence is deliberately kept
 * out of this file (app_config.c's ats_config_load_notify_rules()/
 * ats_config_save_notify_rules() own that, the same split panel_model.c
 * (pure) / panel_discovery.c (wire I/O) already uses). This file owns the
 * in-memory rule set too, so main.c (matching) and web_api.c (editing) go
 * through one source of truth; the two NVS boundary points (boot, save)
 * call ats_notify_rules_set_all() same as any other caller.
 *
 * Deviates from the design's literal "stored as a JSON array" in one way:
 * rules are a fixed-size typed struct, not JSON text, both in memory and in
 * NVS (one blob per rule slot). This firmware has no JSON *parser* anywhere
 * (json_build.c only builds, mqtt/web_api's own precedent) and rules are
 * edited through plain HTML form fields, not a raw JSON editor -- so nothing
 * ever needs to parse rule JSON. Raising ATS_NOTIFY_MAX_RULES later is still
 * just a constant change with no migration, which is what the design notes actually
 * asked for.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ATS_NOTIFY_MAX_RULES       8
#define ATS_NOTIFY_MAX_MATCH_CODES 4
#define ATS_NOTIFY_MAX_MATCH_AREAS 4

/* Bit flags, the design's class list. A rule's match_classes is an OR of
 * these; a match against an event's own (also OR-of-these) classification
 * succeeds on any overlap. */
typedef enum {
    ATS_NOTIFY_CLASS_ALARM   = 1u << 0,
    ATS_NOTIFY_CLASS_TAMPER  = 1u << 1,
    ATS_NOTIFY_CLASS_ARM     = 1u << 2,
    ATS_NOTIFY_CLASS_DISARM  = 1u << 3,
    ATS_NOTIFY_CLASS_TROUBLE = 1u << 4,
    ATS_NOTIFY_CLASS_ACCESS  = 1u << 5,
    ATS_NOTIFY_CLASS_SYSTEM  = 1u << 6,
    ATS_NOTIFY_CLASS_ALL     = 1u << 7,
} ats_notify_class_t;

typedef enum {
    ATS_NOTIFY_AUTH_NONE = 0,
    ATS_NOTIFY_AUTH_BEARER,
    ATS_NOTIFY_AUTH_BASIC,
    ATS_NOTIFY_AUTH_HEADER,
} ats_notify_auth_type_t;

/* Explicit dropdown, not auto-detected from body content -- 2026-08-14,
 * a deliberate choice. Governs two things together: which Content-Type header
 * notify_http.c sends, and which escaping notify_template.c applies to
 * {{var}} substitutions in the BODY (URL substitutions always use
 * ATS_NOTIFY_ESCAPE_URL regardless of this field -- a URL is a URL whether
 * the body behind it is JSON or form-encoded). JSON = 0 so a zeroed struct
 * (every pre-existing rule, on-disk or freshly defaulted) keeps exactly the
 * behaviour this field didn't exist to change. */
typedef enum {
    ATS_NOTIFY_BODY_JSON = 0,
    ATS_NOTIFY_BODY_FORM,
} ats_notify_body_type_t;

/* NVS PERSISTENCE RULE, learned the hard way 2026-08-14: app_config.c
 * stores this struct as one raw blob per rule slot. The first fix for that
 * (an append-only field-ordering discipline, paired with a loader tolerant
 * of a shorter/older blob) survived exactly one more schema change before
 * this field-RESIZE (auth_user/auth_pass growing) broke its core assumption
 * too -- a resize shifts every field after it in memory, same as an insert
 * does, so a length-based "old blob is a prefix of the new one" check can't
 * tell that apart from a same-size-coincidence and would silently misread
 * bytes into the wrong fields instead of cleanly falling back to defaults.
 *
 * Replaced with something that covers every kind of layout change, not
 * just append: app_config.c stores an explicit `ATS_NOTIFY_RULE_SCHEMA_
 * VERSION` (its own constant) as a separate "rule_ver" NVS key alongside
 * the rule blobs. On load, a version mismatch (including "key doesn't
 * exist yet" -- true for any device flashed before this scheme existed)
 * resets every rule to defaults, no exceptions and no attempt to reinterpret
 * old bytes under a new layout. On save, the current version is written
 * back. **Whenever this struct's layout changes AT ALL -- add, remove,
 * resize, or reorder any field -- bump ATS_NOTIFY_RULE_SCHEMA_VERSION in
 * app_config.c.** Forgetting to costs nothing extra (the old, safe,
 * strict-equality blob-size check is still the fallback within one
 * version), but a bumped version is what turns "maybe silently wrong data"
 * into "cleanly reset, with a log line saying why" for every future change,
 * not just append-only ones. See app_config.c's
 * ats_config_load_notify_rules()/ats_config_save_notify_rules(). */
typedef struct {
    bool    enabled;
    char    name[32];

    uint8_t  match_classes;                                /* bitmask; 0 = class filter never matches (rule relies on match_codes instead) */
    uint16_t match_codes[ATS_NOTIFY_MAX_MATCH_CODES];       /* 0xFFFF = unused slot (0x0000 is a real code, zone-in-alarm); non-empty overrides match_classes entirely */
    uint8_t  match_areas[ATS_NOTIFY_MAX_MATCH_AREAS];       /* 0 = unused slot (areas are numbered from 1); empty = no area restriction */
    bool    live_only;                                      /* default true: "backlog events never notify unless explicitly asked for" */

    char    url[128];                                       /* {{var}} template too -- substituted values are URL-percent-encoded */
    char    method[8];                                      /* "POST" or "GET" */

    ats_notify_auth_type_t auth_type;
    char    auth_token[64];                                 /* bearer token, or the HEADER mode's header value */
    char    auth_user[48];                                  /* BASIC mode -- 48 to comfortably fit e.g. a 34-char Twilio Account SID */
    char    auth_pass[48];                                  /* BASIC mode -- was 32, one byte too short for a 32-char Twilio Auth Token; bumped to match auth_user */
    char    auth_header_name[32];                            /* HEADER mode's header name */

    char    body[512];                                      /* {{var}} template */

    uint8_t  retry_count;                                   /* default 3 */
    uint16_t retry_backoff_ms;                               /* default 2000 */

    /* APPENDED, not inserted -- see this struct's own NVS PERSISTENCE RULE
     * comment above. Any field added after this one goes below it, never
     * above. */
    ats_notify_body_type_t body_type;                       /* drives both the Content-Type header and the body's escaping mode */
} ats_notify_rule_t;

/* The one pre-filled, disabled rule shipped out of the box --
 * points at the (not-yet-live) product backend, so enabling the service is
 * "paste a token, tick the box" rather than authoring a rule from scratch. */
void ats_notify_rule_defaults(ats_notify_rule_t *rule);

/* The event's class bits, for a rule's class filter. The answer is
 * event_vocab.c's published class, the same one `/event` and `/alarm` use,
 * so a rule fires on exactly what MQTT labels that way. A few codes without
 * a published name still get a class (notify_rules.c's kUnnamedClasses).
 * ATS_NOTIFY_CLASS_ALL is always set. */
uint8_t ats_notify_classify(uint16_t event_code);

/* True if `rule` should fire for this event. `area_number` is the event's
 * resolved area if the caller has one (arm/disarm always do; a zone event
 * only does when the zone maps to exactly one area), else -1 to skip the
 * area filter entirely -- an unresolvable area errs toward notifying, the
 * opposite of the backlog rule's "err toward not notifying",
 * because a missed real alarm is worse than one extra notification. */
bool ats_notify_rule_matches(const ats_notify_rule_t *rule, uint16_t event_code,
                              bool is_live, int area_number);

/* The in-memory rule set every reader/writer (main.c's matching,
 * web_api.c's editor, app_config.c's NVS boundary) shares. Not persisted by
 * these two -- callers that need persistence call
 * ats_config_save_notify_rules() themselves after ats_notify_rules_set_all().
 * `count` capped to ATS_NOTIFY_MAX_RULES. */
void ats_notify_rules_set_all(const ats_notify_rule_t rules[ATS_NOTIFY_MAX_RULES], uint8_t count);
const ats_notify_rule_t *ats_notify_rules_get_all(uint8_t *count);

/* The ONE scratch array every rule editor builds its new rule set in, before
 * handing it to ats_notify_rules_set_all() + ats_config_save_notify_rules().
 *
 * ats_notify_rule_t is ~900 bytes, so ATS_NOTIFY_MAX_RULES of them is 7.2 KB
 * -- far too much for any task stack here (app_main's is 4 KB and a stack
 * local at that exact site produced a real stack-protection panic on
 * 2026-08-14; httpd's handlers are several calls deep in their own buffers).
 * So each site made its own function-local `static`, and by v0.60.2 there
 * were FIVE of them -- 36 KB of .bss for a buffer that is live for
 * microseconds at a time, in a firmware whose OTA path was failing for want
 * of 17 KB of contiguous heap. Static DRAM is heap that never existed.
 *
 * Sharing is safe because the writers are mutually exclusive by construction,
 * not by luck: the four /notify handlers all run on esp_http_server's single
 * worker task, which processes requests sequentially (max_open_sockets is
 * connection concurrency, not handler concurrency -- see web_server.c), and
 * app_main()'s boot-time load runs before that task exists. Anything that
 * ever calls this from a THIRD context needs a mutex, not a sixth array. */
ats_notify_rule_t *ats_notify_rules_scratch(void);

#ifdef __cplusplus
}
#endif
