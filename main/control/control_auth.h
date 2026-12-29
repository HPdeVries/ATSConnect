#pragma once

/* Control PIN verification + lockout.
 * extended for 5 named users + per-user area authorization.
 *
 * Sits ABOVE panel/ (panel_control.c stays a pure protocol module that knows
 * nothing about PINs, the design's own layering requirement) and is called
 * by both the MQTT control consumer (main.c) and, if a web control path is
 * ever added, web_api.c -- so nothing reaches panel_control's FIFO
 * unauthorised.
 *
 * Deliberately free of any OS-random dependency: ats_control_auth_hash_pin()
 * takes caller-supplied salt bytes (e.g. esp_fill_random() at the call site,
 * see web_server.c's ats_web_set_control_user_pin()) rather than generating
 * its own, and ats_control_auth_verify() takes the current time as a
 * parameter rather than reading a clock -- both are what keep this module
 * portable and host-testable (test/host/test_control_auth.c), matching every
 * other panel/-adjacent timing module in this codebase.
 *
 * Portable C, no ESP-IDF dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 4-8 digits, numeric only -- REMOTE_CODE renders a numeric keypad
 * in HA, so a text PIN would be untypeable. */
#define ATS_CONTROL_PIN_MIN_LEN 4
#define ATS_CONTROL_PIN_MAX_LEN 8

/* Up to 5 independently named PIN codes, each authorized for its own subset
 * of the panel's areas (bit mask, up to ATS_MODEL_MAX_AREAS==16 -- this
 * module doesn't depend on model/ so the constant is repeated here, not
 * shared). control_pin_arm and control_enabled (app_config.h) stay global,
 * not per-user -- deliberate, a deliberate choice: one shared policy for
 * "does arming need a PIN at all", 5 independent identities for "whose PIN
 * was it and which areas may it use". */
#define ATS_CONTROL_MAX_USERS     5
#define ATS_CONTROL_USER_NAME_MAX 10

/* One slot. "" name / empty pin_hash means "unused" -- pin_hash[0]=='\0' is
 * the actual unused test (matches app_config.h's old single-PIN convention:
 * empty hash = unset), name is cosmetic/attribution only and never gates
 * anything. area_mask bit (n-1) = area n, same convention as app_config.h's
 * area_force_on/off; 0 = no restriction (all areas) -- mirrors
 * notify_rules.h's own match_areas "empty = no restriction". Applies to
 * ARM/DISARM only; zone bypass is never area-gated (a zone isn't reliably
 * one area -- common-area zones -- and a deliberate choice was specifically about
 * arm/disarm). */
typedef struct {
    char     name[ATS_CONTROL_USER_NAME_MAX + 1];
    char     pin_hash[65]; /* hex SHA-256(salt || pin) + NUL; "" = slot unused */
    char     pin_salt[33]; /* 16 random bytes, hex + NUL */
    uint16_t area_mask;
} ats_control_user_t;

typedef enum {
    ATS_CONTROL_AUTH_ACCEPTED = 0,    /* no PIN required for this action, or the supplied code matched and (for arm/disarm) the area is authorized */
    ATS_CONTROL_AUTH_BAD_PIN,         /* PIN required: code absent/malformed/wrong, or matches no configured user */
    ATS_CONTROL_AUTH_LOCKED_OUT,      /* 5 consecutive failures inside the window -- refused even with the correct PIN */
    ATS_CONTROL_AUTH_NOT_PERMITTED,   /* code matched a configured user, but that user's area_mask doesn't include this area -- NOT a lockout-counted failure */
} ats_control_auth_result_t;

typedef enum {
    ATS_CONTROL_AUTH_ARM = 0,   /* gated only when control_pin_arm is true (default: false); area_mask checked */
    ATS_CONTROL_AUTH_DISARM,    /* always gated once any user is configured; area_mask checked */
    ATS_CONTROL_AUTH_BYPASS,    /* zone bypass ON or OFF -- always gated once any user is configured, never area-checked */
} ats_control_auth_action_t;

/* Verifies `code`/`code_len` (may be NULL/0 -- "no code supplied") against
 * `users`. `pin_arm` is config's control_pin_arm (global). `area` is the
 * 1-based area number for ARM/DISARM (ignored for BYPASS).
 *
 * The literal string "None" is treated as absent (HA renders a
 * missing code through Jinja as Python's `None`, so `code_arm_required:
 * false` produces a payload literally containing that word). Anything
 * non-numeric or longer than ATS_CONTROL_PIN_MAX_LEN is rejected before
 * hashing (a malformed guess costs a length/digit check, never a
 * SHA-256).
 *
 * Maintains its own RAM-only lockout state (reboot clears it,
 * deliberately -- see this function's own spec section for why), shared
 * across all 5 users (not per-user -- one brute-force signal is enough).
 * `now_ms` drives both the lockout window and its expiry.
 *
 * Order of checks matters and is part of the contract, not an
 * implementation detail: lockout is checked BEFORE the supplied code is
 * even looked at, so a correct PIN offered during lockout still comes back
 * LOCKED_OUT (test 13g's "the sixth attempt is refused even with the
 * correct PIN"). A failure that trips the threshold returns BAD_PIN for
 * THAT call -- only the next (6th+) call sees LOCKED_OUT. A NOT_PERMITTED
 * result (right PIN, wrong area) does NOT count toward the lockout --
 * only a genuinely wrong/absent code does.
 *
 * `matched_idx_out` (may be NULL) receives the index (0..4) of the user
 * whose PIN matched on ACCEPTED or NOT_PERMITTED, or -1 for BAD_PIN/
 * LOCKED_OUT (no identity established). */
ats_control_auth_result_t ats_control_auth_verify(const ats_control_user_t users[ATS_CONTROL_MAX_USERS], bool pin_arm,
                                                    ats_control_auth_action_t action, uint8_t area,
                                                    const char *code, size_t code_len,
                                                    int64_t now_ms, int8_t *matched_idx_out);

/* Resets the in-RAM lockout counters. Exists mainly so host tests can
 * isolate cases without a fresh process; main.c has no real reason to call
 * this (a reboot already clears it by construction). */
void ats_control_auth_reset_lockout(void);

/* True if `pin` is ATS_CONTROL_PIN_MIN_LEN..MAX_LEN numeric digits.
 * Validate before hashing/storing a newly-set PIN ("refuse fewer
 * than 4"). Does not touch config or NVS. */
bool ats_control_auth_pin_valid(const char *pin);

/* Computes hex SHA-256(salt || pin) into `hash_out[65]` and hex-encodes
 * `salt_bytes` (16 bytes, caller-supplied randomness) into `salt_out[33]` --
 * the same stored shape as web_pass_hash/web_pass_salt, reusing
 * ats_sha256.c. Used when the web UI sets or changes a user's PIN; does not
 * touch NVS itself, and does not validate `pin` -- call
 * ats_control_auth_pin_valid() first. */
void ats_control_auth_hash_pin(const char *pin, const uint8_t salt_bytes[16], char hash_out[65], char salt_out[33]);

#ifdef __cplusplus
}
#endif
