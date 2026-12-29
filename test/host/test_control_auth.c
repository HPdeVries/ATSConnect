/* control_auth.c's PIN
 * verification and lockout state machine, in isolation from MQTT parsing
 * and panel_control. Every test starts with ats_control_auth_reset_lockout()
 * so the module's static lockout state never leaks between cases. */

#include <string.h>

#include "control_auth.h"
#include "test_util.h"

static const uint8_t kSalt[16] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                    0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10 };
static const uint8_t kSalt2[16] = { 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
                                     0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20 };

/* All 5 slots empty except slot 0, which gets `pin`/`area_mask`. Covers
 * every single-user test below -- area is irrelevant to most of them, so
 * area_mask=0 (no restriction) keeps those tests focused on what they're
 * actually testing. */
static void one_user(ats_control_user_t users[ATS_CONTROL_MAX_USERS], const char *pin, uint16_t area_mask)
{
    memset(users, 0, ATS_CONTROL_MAX_USERS * sizeof(users[0]));
    strcpy(users[0].name, "Alice");
    ats_control_auth_hash_pin(pin, kSalt, users[0].pin_hash, users[0].pin_salt);
    users[0].area_mask = area_mask;
}

static void test_no_pin_set_always_accepted(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    memset(users, 0, sizeof(users));
    int8_t idx = -2;
    ats_control_auth_result_t r =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, NULL, 0, 0, &idx);
    EXPECT_EQ_U(r, ATS_CONTROL_AUTH_ACCEPTED);
    EXPECT(idx == -1); /* no identity, even though "accepted" */
}

static void test_correct_pin_accepted(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", 0);
    int8_t idx = -1;
    ats_control_auth_result_t r =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "1234", 4, 1000, &idx);
    EXPECT_EQ_U(r, ATS_CONTROL_AUTH_ACCEPTED);
    EXPECT_EQ_U((unsigned)idx, 0);
}

static void test_wrong_pin_rejected(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", 0);
    ats_control_auth_result_t r =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "9999", 4, 1000, NULL);
    EXPECT_EQ_U(r, ATS_CONTROL_AUTH_BAD_PIN);
}

static void test_absent_pin_required_rejected(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", 0);
    ats_control_auth_result_t r =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, NULL, 0, 1000, NULL);
    EXPECT_EQ_U(r, ATS_CONTROL_AUTH_BAD_PIN);
}

static void test_arm_not_required_by_default(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", 0);
    /* control_pin_arm=false (the default) -- arm proceeds unchecked,
     * matching test 13f's "arm still works with no dialog and its
     * armed_away:None payload is accepted". */
    ats_control_auth_result_t r1 =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_ARM, 1, "None", 4, 1000, NULL);
    EXPECT_EQ_U(r1, ATS_CONTROL_AUTH_ACCEPTED);
    ats_control_auth_result_t r2 =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_ARM, 1, NULL, 0, 1000, NULL);
    EXPECT_EQ_U(r2, ATS_CONTROL_AUTH_ACCEPTED);
}

static void test_arm_required_when_pin_arm_true(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", 0);
    ats_control_auth_result_t r1 =
        ats_control_auth_verify(users, true, ATS_CONTROL_AUTH_ARM, 1, NULL, 0, 1000, NULL);
    EXPECT_EQ_U(r1, ATS_CONTROL_AUTH_BAD_PIN);
    ats_control_auth_result_t r2 =
        ats_control_auth_verify(users, true, ATS_CONTROL_AUTH_ARM, 1, "1234", 4, 2000, NULL);
    EXPECT_EQ_U(r2, ATS_CONTROL_AUTH_ACCEPTED);
}

static void test_bypass_always_gated_regardless_of_pin_arm(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", 0);
    ats_control_auth_result_t r =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_BYPASS, 1, NULL, 0, 1000, NULL);
    EXPECT_EQ_U(r, ATS_CONTROL_AUTH_BAD_PIN);
}

static void test_none_literal_treated_as_absent(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", 0);
    /* HA renders a missing code through Jinja as Python's `None` when the
     * action doesn't require one. */
    ats_control_auth_result_t r =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "None", 4, 1000, NULL);
    EXPECT_EQ_U(r, ATS_CONTROL_AUTH_BAD_PIN);
}

static void test_non_numeric_rejected(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", 0);
    ats_control_auth_result_t r =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "12a4", 4, 1000, NULL);
    EXPECT_EQ_U(r, ATS_CONTROL_AUTH_BAD_PIN);
}

static void test_over_length_rejected(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "12345678", 0); /* ATS_CONTROL_PIN_MAX_LEN itself */
    ats_control_auth_result_t r =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "123456789", 9, 1000, NULL);
    EXPECT_EQ_U(r, ATS_CONTROL_AUTH_BAD_PIN);
}

static void test_lockout_after_five_failures(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", 0);
    for (int i = 0; i < 5; i++) {
        ats_control_auth_result_t r =
            ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "0000", 4, 1000 + i, NULL);
        EXPECT_EQ_U(r, ATS_CONTROL_AUTH_BAD_PIN); /* the 5th failure is still bad_pin, not locked_out yet */
    }
    /* the 6th attempt, even with the CORRECT PIN, is refused -- test 13g's
     * "the sixth attempt is refused even with the correct PIN". */
    ats_control_auth_result_t r6 =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "1234", 4, 2000, NULL);
    EXPECT_EQ_U(r6, ATS_CONTROL_AUTH_LOCKED_OUT);
}

static void test_lockout_expires(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", 0);
    for (int i = 0; i < 5; i++) {
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "0000", 4, 0, NULL);
    }
    ats_control_auth_result_t still_locked =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "1234", 4, 4LL * 60 * 1000, NULL);
    EXPECT_EQ_U(still_locked, ATS_CONTROL_AUTH_LOCKED_OUT); /* 4 min later -- still inside the 5 min window */
    ats_control_auth_result_t after =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "1234", 4, 5LL * 60 * 1000 + 1, NULL);
    EXPECT_EQ_U(after, ATS_CONTROL_AUTH_ACCEPTED); /* just past 5 min -- expired, and this PIN is correct */
}

static void test_success_resets_fail_counter(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", 0);
    for (int i = 0; i < 4; i++) {
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "0000", 4, i, NULL);
    }
    ats_control_auth_result_t r =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "1234", 4, 100, NULL);
    EXPECT_EQ_U(r, ATS_CONTROL_AUTH_ACCEPTED); /* resets the counter instead of ever locking */
    for (int i = 0; i < 4; i++) {
        ats_control_auth_result_t rr =
            ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "0000", 4, 200 + i, NULL);
        EXPECT_EQ_U(rr, ATS_CONTROL_AUTH_BAD_PIN);
    }
    /* only 4 failures since the reset -- not locked */
    ats_control_auth_result_t ok =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "1234", 4, 300, NULL);
    EXPECT_EQ_U(ok, ATS_CONTROL_AUTH_ACCEPTED);
}

static void test_pin_valid(void)
{
    EXPECT(ats_control_auth_pin_valid("1234"));
    EXPECT(ats_control_auth_pin_valid("12345678"));
    EXPECT(!ats_control_auth_pin_valid("123"));       /* too short */
    EXPECT(!ats_control_auth_pin_valid("123456789")); /* too long */
    EXPECT(!ats_control_auth_pin_valid("12a4"));      /* non-numeric */
    EXPECT(!ats_control_auth_pin_valid(""));
}

static void test_hash_pin_deterministic_and_salt_sensitive(void)
{
    char hash1[65], salt1[33], hash2[65], salt2[33];
    ats_control_auth_hash_pin("5678", kSalt, hash1, salt1);
    ats_control_auth_hash_pin("5678", kSalt, hash2, salt2);
    EXPECT(strcmp(hash1, hash2) == 0);
    EXPECT(strcmp(salt1, salt2) == 0);

    uint8_t other_salt[16];
    memcpy(other_salt, kSalt, 16);
    other_salt[0] ^= 0xFF;
    char hash3[65], salt3[33];
    ats_control_auth_hash_pin("5678", other_salt, hash3, salt3);
    EXPECT(strcmp(hash1, hash3) != 0);
}

/* ---- Multi-user / area-authorization cases, new for the 5-user model. ---- */

static void test_area_mask_permits_and_denies(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", (uint16_t)((1u << 0) | (1u << 2))); /* areas 1 and 3 only */

    int8_t idx = -1;
    ats_control_auth_result_t r1 =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "1234", 4, 1000, &idx);
    EXPECT_EQ_U(r1, ATS_CONTROL_AUTH_ACCEPTED);
    EXPECT_EQ_U((unsigned)idx, 0);

    ats_control_auth_result_t r2 =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 2, "1234", 4, 1001, &idx);
    EXPECT_EQ_U(r2, ATS_CONTROL_AUTH_NOT_PERMITTED);
    EXPECT_EQ_U((unsigned)idx, 0); /* identity IS established even though the area is refused */

    ats_control_auth_result_t r3 =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 3, "1234", 4, 1002, &idx);
    EXPECT_EQ_U(r3, ATS_CONTROL_AUTH_ACCEPTED);
}

static void test_area_mask_zero_means_all_areas(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", 0);
    for (uint8_t area = 1; area <= 16; area++) {
        ats_control_auth_result_t r =
            ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, area, "1234", 4, 1000 + area, NULL);
        EXPECT_EQ_U(r, ATS_CONTROL_AUTH_ACCEPTED);
    }
}

static void test_bypass_ignores_area_mask(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", (uint16_t)(1u << 0)); /* area 1 only */
    /* Bypass is never area-gated, even though this user's mask would refuse
     * area 5 for arm/disarm -- a deliberate choice was specifically about arm/disarm. */
    ats_control_auth_result_t r =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_BYPASS, 5, "1234", 4, 1000, NULL);
    EXPECT_EQ_U(r, ATS_CONTROL_AUTH_ACCEPTED);
}

static void test_not_permitted_does_not_count_toward_lockout(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    one_user(users, "1234", (uint16_t)(1u << 0)); /* area 1 only */
    /* Ten NOT_PERMITTED hits (right PIN, wrong area every time) must never
     * lock the user out -- only a genuinely wrong/absent code should. */
    for (int i = 0; i < 10; i++) {
        ats_control_auth_result_t r =
            ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 2, "1234", 4, 1000 + i, NULL);
        EXPECT_EQ_U(r, ATS_CONTROL_AUTH_NOT_PERMITTED);
    }
    ats_control_auth_result_t still_ok =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 1, "1234", 4, 2000, NULL);
    EXPECT_EQ_U(still_ok, ATS_CONTROL_AUTH_ACCEPTED);
}

static void test_second_user_matches_independently(void)
{
    ats_control_auth_reset_lockout();
    ats_control_user_t users[ATS_CONTROL_MAX_USERS];
    memset(users, 0, sizeof(users));
    strcpy(users[0].name, "Alice");
    ats_control_auth_hash_pin("1111", kSalt, users[0].pin_hash, users[0].pin_salt);
    users[0].area_mask = (uint16_t)(1u << 0); /* area 1 only */
    strcpy(users[2].name, "Bob");
    ats_control_auth_hash_pin("2222", kSalt2, users[2].pin_hash, users[2].pin_salt);
    users[2].area_mask = (uint16_t)(1u << 1); /* area 2 only */

    int8_t idx = -1;
    ats_control_auth_result_t r1 =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 2, "2222", 4, 1000, &idx);
    EXPECT_EQ_U(r1, ATS_CONTROL_AUTH_ACCEPTED);
    EXPECT_EQ_U((unsigned)idx, 2); /* Bob's slot, not Alice's */

    ats_control_auth_result_t r2 =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 2, "1111", 4, 1001, &idx);
    EXPECT_EQ_U(r2, ATS_CONTROL_AUTH_NOT_PERMITTED); /* Alice matched, but area 2 isn't hers */
    EXPECT_EQ_U((unsigned)idx, 0);

    ats_control_auth_result_t r3 =
        ats_control_auth_verify(users, false, ATS_CONTROL_AUTH_DISARM, 2, "9999", 4, 1002, &idx);
    EXPECT_EQ_U(r3, ATS_CONTROL_AUTH_BAD_PIN); /* matches neither */
}

int main(void)
{
    test_no_pin_set_always_accepted();
    test_correct_pin_accepted();
    test_wrong_pin_rejected();
    test_absent_pin_required_rejected();
    test_arm_not_required_by_default();
    test_arm_required_when_pin_arm_true();
    test_bypass_always_gated_regardless_of_pin_arm();
    test_none_literal_treated_as_absent();
    test_non_numeric_rejected();
    test_over_length_rejected();
    test_lockout_after_five_failures();
    test_lockout_expires();
    test_success_resets_fail_counter();
    test_pin_valid();
    test_hash_pin_deterministic_and_salt_sensitive();
    test_area_mask_permits_and_denies();
    test_area_mask_zero_means_all_areas();
    test_bypass_ignores_area_mask();
    test_not_permitted_does_not_count_toward_lockout();
    test_second_user_matches_independently();
    return test_summary("test_control_auth");
}
