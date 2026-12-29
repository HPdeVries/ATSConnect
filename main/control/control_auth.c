#include "control_auth.h"

#include <ctype.h>
#include <string.h>

#include "ats_sha256.h"

/* 5 consecutive failures -> refuse every PIN-gated command for 5
 * minutes, matching the design's web login rate limit rather than inventing a
 * second shape. RAM-only, deliberately (see control_auth.h). */
#define ATS_CONTROL_LOCKOUT_THRESHOLD 5
#define ATS_CONTROL_LOCKOUT_MS        (5LL * 60 * 1000)

static unsigned s_fail_count;
static int64_t  s_locked_until_ms; /* 0 = not locked */

static void hex_encode(const uint8_t *in, size_t len, char *out)
{
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2]     = kHex[in[i] >> 4];
        out[i * 2 + 1] = kHex[in[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Returns bytes decoded, or -1 on malformed input (odd length, non-hex
 * char, or more than out_cap bytes worth) -- a corrupt/short stored salt
 * must never be silently truncated into a different, wrong salt. */
static int hex_decode(const char *hex, uint8_t *out, size_t out_cap)
{
    size_t len = strlen(hex);
    if (len == 0 || (len % 2) != 0 || len / 2 > out_cap) {
        return -1;
    }
    for (size_t i = 0; i < len / 2; i++) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return -1;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return (int)(len / 2);
}

/* Both sides are always a fixed 64-hex-char SHA-256 digest when real, so
 * this loop always runs the same number of iterations for the case that
 * actually matters (a genuine hash vs. an attacker's guess) -- avoids an
 * early-exit strcmp() leaking how many leading hex chars matched. */
static bool consttime_streq(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    if (la != lb) {
        return false;
    }
    uint8_t diff = 0;
    for (size_t i = 0; i < la; i++) {
        diff = (uint8_t)(diff | ((uint8_t)a[i] ^ (uint8_t)b[i]));
    }
    return diff == 0;
}

void ats_control_auth_hash_pin(const char *pin, const uint8_t salt_bytes[16], char hash_out[65], char salt_out[33])
{
    hex_encode(salt_bytes, 16, salt_out);

    uint8_t combined[16 + ATS_CONTROL_PIN_MAX_LEN];
    memcpy(combined, salt_bytes, 16);
    size_t pin_len = strlen(pin);
    if (pin_len > ATS_CONTROL_PIN_MAX_LEN) {
        pin_len = ATS_CONTROL_PIN_MAX_LEN; /* ats_control_auth_pin_valid() enforces this bound before it ever matters */
    }
    memcpy(combined + 16, pin, pin_len);

    ats_sha256_hex(combined, 16 + pin_len, hash_out);
}

bool ats_control_auth_pin_valid(const char *pin)
{
    size_t len = strlen(pin);
    if (len < ATS_CONTROL_PIN_MIN_LEN || len > ATS_CONTROL_PIN_MAX_LEN) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (!isdigit((unsigned char)pin[i])) {
            return false;
        }
    }
    return true;
}

/* "None" (Python's None, rendered by Jinja when HA has no code configured
 * for an action it doesn't require one for) and an empty/absent
 * code both count as "no code supplied". */
static bool code_is_absent(const char *code, size_t code_len)
{
    if (code == NULL || code_len == 0) {
        return true;
    }
    return code_len == 4 && memcmp(code, "None", 4) == 0;
}

static bool code_is_well_formed(const char *code, size_t code_len)
{
    if (code_len == 0 || code_len > ATS_CONTROL_PIN_MAX_LEN) {
        return false;
    }
    for (size_t i = 0; i < code_len; i++) {
        if (!isdigit((unsigned char)code[i])) {
            return false;
        }
    }
    return true;
}

void ats_control_auth_reset_lockout(void)
{
    s_fail_count = 0;
    s_locked_until_ms = 0;
}

/* Returns the index of the first non-empty slot whose hash matches `code`,
 * or -1 if none match (including "code absent/malformed", which never
 * bothers hashing at all). */
static int8_t find_matching_user(const ats_control_user_t users[ATS_CONTROL_MAX_USERS],
                                  const char *code, size_t code_len)
{
    if (code_is_absent(code, code_len) || !code_is_well_formed(code, code_len)) {
        return -1;
    }
    for (int8_t i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
        if (users[i].pin_hash[0] == '\0') {
            continue;
        }
        uint8_t salt_bytes[16];
        int salt_len = hex_decode(users[i].pin_salt, salt_bytes, sizeof(salt_bytes));
        if (salt_len != 16) {
            continue;
        }
        uint8_t combined[16 + ATS_CONTROL_PIN_MAX_LEN];
        memcpy(combined, salt_bytes, 16);
        memcpy(combined + 16, code, code_len);
        char candidate_hash[65];
        ats_sha256_hex(combined, 16 + code_len, candidate_hash);
        if (consttime_streq(candidate_hash, users[i].pin_hash)) {
            return i;
        }
    }
    return -1;
}

static bool any_user_configured(const ats_control_user_t users[ATS_CONTROL_MAX_USERS])
{
    for (int i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
        if (users[i].pin_hash[0] != '\0') {
            return true;
        }
    }
    return false;
}

ats_control_auth_result_t ats_control_auth_verify(const ats_control_user_t users[ATS_CONTROL_MAX_USERS], bool pin_arm,
                                                    ats_control_auth_action_t action, uint8_t area,
                                                    const char *code, size_t code_len,
                                                    int64_t now_ms, int8_t *matched_idx_out)
{
    if (matched_idx_out) {
        *matched_idx_out = -1;
    }

    if (!any_user_configured(users)) {
        return ATS_CONTROL_AUTH_ACCEPTED; /* feature off */
    }

    bool required = (action != ATS_CONTROL_AUTH_ARM) || pin_arm;
    if (!required) {
        return ATS_CONTROL_AUTH_ACCEPTED; /* arming, and control_pin_arm is false -- the default */
    }

    if (s_locked_until_ms != 0) {
        if (now_ms < s_locked_until_ms) {
            return ATS_CONTROL_AUTH_LOCKED_OUT; /* still locked -- even a correct PIN is refused */
        }
        s_locked_until_ms = 0;
        s_fail_count = 0;
    }

    int8_t matched = find_matching_user(users, code, code_len);
    if (matched < 0) {
        s_fail_count++;
        if (s_fail_count >= ATS_CONTROL_LOCKOUT_THRESHOLD) {
            s_locked_until_ms = now_ms + ATS_CONTROL_LOCKOUT_MS;
        }
        return ATS_CONTROL_AUTH_BAD_PIN;
    }

    s_fail_count = 0;
    if (matched_idx_out) {
        *matched_idx_out = matched;
    }

    if (action != ATS_CONTROL_AUTH_BYPASS && area >= 1 && area <= 16) {
        uint16_t mask = users[matched].area_mask;
        if (mask != 0 && (mask & (uint16_t)(1u << (area - 1))) == 0) {
            return ATS_CONTROL_AUTH_NOT_PERMITTED; /* right PIN, wrong area -- not a lockout-counted failure */
        }
    }

    return ATS_CONTROL_AUTH_ACCEPTED;
}
