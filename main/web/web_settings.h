#pragma once

/* Sectioned POST /settings dispatch.
 * Pulled out of web_api.c so the load-bearing invariant ("saving
 * one section never touches another section's fields") can be host-tested
 * (test/host/test_web_sections.c) -- web_api.c's settings_post_handler owns
 * only the HTTP body read and the two ESP-IDF-only secret hashes
 * (web_pass/control_pin need esp_fill_random, web_server.c's job); this
 * module does the field parsing, validation and cfg mutation, and depends
 * on nothing but app_config.h, control_auth.h and ats_hostname.h -- all
 * three already portable and host-tested.
 *
 * Portable C, no ESP-IDF dependency, host-testable.
 */

#include <stdbool.h>
#include <stddef.h>

#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* the design's page map: panel is install-time, mqtt is integration-time,
 * control is the one dangerous group, device is cosmetic plus the web
 * password. UNKNOWN is what a missing/unrecognised `sect` field maps to --
 * ats_settings_apply_section() always fails closed on it. */
typedef enum {
    ATS_SETTINGS_SECT_UNKNOWN = 0,
    ATS_SETTINGS_SECT_PANEL,
    ATS_SETTINGS_SECT_MQTT,
    ATS_SETTINGS_SECT_CONTROL,
    ATS_SETTINGS_SECT_DEVICE,
    ATS_SETTINGS_SECT_WIFI,
    /* ATS_BOARD_HAS_ETHERNET boards only -- the section exists and can be
     * applied regardless of board (dead config on any other board, same as
     * the fields themselves), but web_api.c only links to it, and only
     * renders its form, on a board with a second interface. */
    ATS_SETTINGS_SECT_ETHERNET,
} ats_settings_section_t;

ats_settings_section_t ats_settings_section_from_str(const char *s);
const char *ats_settings_section_to_str(ats_settings_section_t sect);

/* The WiFi section's blank-password rule, which is not the same "blank keeps
 * the current value" every other secret field here uses, and is the one thing
 * about this section worth reading before touching it:
 *
 *   - SSID unchanged, password blank -> keep the stored password. (Someone
 *     opened the page and saved without meaning to change the password.)
 *   - SSID changed, password blank   -> the new network is OPEN, store an
 *     empty password.
 *
 * Carrying the old password over to a different SSID is guaranteed wrong --
 * it cannot be the right credential for a network it was never issued for --
 * so "keep" is not a safe default there, and silently keeping it would send
 * the device off to fail an association with no way to tell why. An empty
 * SSID is rejected outright: clearing WiFi entirely is the "forget WiFi"
 * button's job (web_api.c), not a side effect of saving a form.
 *
 * the design's reboot-pending banner: true for all five sections. panel/mqtt/
 * device apply only on the next boot (hostname, panel address/password, the
 * broker connection); control's PIN fields ARE read live, but
 * control_enabled itself is only re-checked when MQTT (re)connects (see
 * main.c's on_mqtt_connected()), so its master switch doesn't apply
 * promptly either. */
bool ats_settings_section_needs_reboot(ats_settings_section_t sect);

/* Out-params for the fields that need real randomness to hash
 * (esp_fill_random, ESP-IDF-only) -- ats_settings_apply_section() validates
 * their format/length but leaves the actual hashing to the caller
 * (web_server.h's ats_web_set_password()/ats_web_set_control_user_pin()/
 * ats_web_clear_control_user()). Empty string / false means "no change" (the
 * same blank-means-keep convention every other secret field in this
 * codebase already uses) -- a control user's name and area_mask are NOT
 * secrets and are written straight into cfg->control_users[i] by
 * apply_control(), only the plaintext PIN itself needs to leave cfg. */
typedef struct {
    char web_pass[ATS_CFG_STR_MAX];
    char control_pin[ATS_CONTROL_MAX_USERS][16];
    bool control_pin_clear[ATS_CONTROL_MAX_USERS];
} ats_settings_secrets_t;

/* Applies ONLY `sect`'s fields, parsed from the already-decoded
 * x-www-form-urlencoded `body`, to `cfg` -- every field belonging to
 * another section is left byte-for-byte untouched.
 *
 * Fails closed: every field for the section is validated BEFORE any of them
 * are written to `cfg`, so a validation failure partway through never
 * leaves a half-applied section -- `cfg` is provably unmodified whenever
 * this returns false, and `*error` is set to a short, static, user-facing
 * string. `sect == ATS_SETTINGS_SECT_UNKNOWN` always fails this way; the
 * caller is expected to have already mapped a missing/unrecognised `sect`
 * form field to this value before calling. */
bool ats_settings_apply_section(ats_settings_section_t sect, const char *body,
                                 ats_config_t *cfg, ats_settings_secrets_t *secrets,
                                 const char **error);

#ifdef __cplusplus
}
#endif
