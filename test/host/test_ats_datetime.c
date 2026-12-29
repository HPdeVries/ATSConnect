/* ats_datetime.c's decode + comparable-seconds value,
 * pinned against the two real-panel samples the design notes
 * already cross-checked by hand. */

#include "ats_datetime.h"
#include "test_util.h"

static void test_event_fixture(void)
{
    /* DATE=0xC90C TIME=0x6DBD -> 2026-08-12 13:45:58, flag=1 */
    ats_datetime_t dt;
    ats_datetime_decode(0xC90C, 0x6DBD, &dt);
    EXPECT_EQ_U(dt.flag, 1);
    EXPECT_EQ_U(dt.year, 2026);
    EXPECT_EQ_U(dt.month, 8);
    EXPECT_EQ_U(dt.day, 12);
    EXPECT_EQ_U(dt.hour, 13);
    EXPECT_EQ_U(dt.minute, 45);
    EXPECT_EQ_U(dt.second, 58);
}

static void test_register_18_example(void)
{
    /* bytes 03 C9 87 BC -> DATE=0xC903 TIME=0xBC87 ->
     * 2026-08-03 23:36:14 */
    ats_datetime_t dt;
    ats_datetime_decode(0xC903, 0xBC87, &dt);
    EXPECT_EQ_U(dt.flag, 1);
    EXPECT_EQ_U(dt.year, 2026);
    EXPECT_EQ_U(dt.month, 8);
    EXPECT_EQ_U(dt.day, 3);
    EXPECT_EQ_U(dt.hour, 23);
    EXPECT_EQ_U(dt.minute, 36);
    EXPECT_EQ_U(dt.second, 14);
}

static void test_encode_is_exact_inverse_of_decode(void)
{
    /* Round-trip both pinned real-panel samples through decode then encode
     * and expect the identical raw wire bytes back -- the strongest
     * available check on encode() without a third real write/read capture,
     * and immune to any transcription slip in either sample's prose. */
    ats_datetime_t dt;

    ats_datetime_decode(0xC90C, 0x6DBD, &dt);
    uint16_t date_raw, time_raw;
    ats_datetime_encode(&dt, &date_raw, &time_raw);
    EXPECT_EQ_U(date_raw, 0xC90C);
    EXPECT_EQ_U(time_raw, 0x6DBD);

    ats_datetime_decode(0xC903, 0xBC87, &dt);
    ats_datetime_encode(&dt, &date_raw, &time_raw);
    EXPECT_EQ_U(date_raw, 0xC903);
    EXPECT_EQ_U(time_raw, 0xBC87);
}

static void test_encode_truncates_odd_seconds(void)
{
    /* seconds have 2-second resolution -- truncate,
     * never round (rounding 59s up would carry into the next minute). */
    ats_datetime_t dt = { 2026, 8, 14, 12, 0, 59, true };
    uint16_t date_raw, time_raw;
    ats_datetime_encode(&dt, &date_raw, &time_raw);

    ats_datetime_t back;
    ats_datetime_decode(date_raw, time_raw, &back);
    EXPECT_EQ_U(back.hour, 12);
    EXPECT_EQ_U(back.minute, 0);
    EXPECT_EQ_U(back.second, 58); /* 59 truncated down, not rounded to 60/next minute */
}

static void test_encode_always_sets_flag(void)
{
    /* "a client should therefore write 1, not 0" --
     * panel_clock.c is expected to pass flag=true; encode() itself just
     * writes whatever it's given verbatim (checked here both ways so a
     * future caller bug -- forgetting to set flag=true -- fails loudly
     * as a wrong bit, not a silently-accepted false). */
    ats_datetime_t dt = { 2026, 8, 14, 12, 0, 0, true };
    uint16_t date_raw, time_raw;
    ats_datetime_encode(&dt, &date_raw, &time_raw);
    EXPECT_EQ_U((date_raw >> 15) & 0x01, 1);

    dt.flag = false;
    ats_datetime_encode(&dt, &date_raw, &time_raw);
    EXPECT_EQ_U((date_raw >> 15) & 0x01, 0);
}

static void test_to_seconds_orders_correctly(void)
{
    ats_datetime_t earlier = { 2026, 8, 3, 23, 36, 14, true };
    ats_datetime_t later   = { 2026, 8, 12, 13, 45, 58, true };
    EXPECT(ats_datetime_to_seconds(&later) > ats_datetime_to_seconds(&earlier));
}

static void test_to_seconds_exact_delta(void)
{
    /* Two timestamps 90 seconds apart (within the same minute boundary)
     * must differ by exactly 90 in the comparable value. */
    ats_datetime_t a = { 2026, 8, 12, 13, 45, 0, false };
    ats_datetime_t b = { 2026, 8, 12, 13, 46, 30, false };
    EXPECT_EQ_U(ats_datetime_to_seconds(&b) - ats_datetime_to_seconds(&a), 90);
}

static void test_to_seconds_crosses_month_and_year(void)
{
    /* 2026-12-31 23:59:58 -> 2027-01-01 00:00:00-ish (2s later, rounded to
     * the field's 2s resolution) must be exactly 2 seconds greater. */
    ats_datetime_t before = { 2026, 12, 31, 23, 59, 58, false };
    ats_datetime_t after  = { 2027, 1, 1, 0, 0, 0, false };
    EXPECT_EQ_U(ats_datetime_to_seconds(&after) - ats_datetime_to_seconds(&before), 2);
}

static void test_backlog_cutoff_arithmetic(void)
{
    /* "event timestamp < t0 - 60s". An event exactly
     * 61s before t0 must fail the live test; one exactly 59s before must
     * pass -- the boundary the backlog rule actually depends on. */
    ats_datetime_t t0_dt = { 2026, 8, 12, 13, 45, 58, true };
    int64_t t0 = ats_datetime_to_seconds(&t0_dt);

    ats_datetime_t old_dt = { 2026, 8, 12, 13, 44, 56, true }; /* 62s earlier (2s resolution) */
    ats_datetime_t recent_dt = { 2026, 8, 12, 13, 45, 0, true }; /* 58s earlier */

    EXPECT(ats_datetime_to_seconds(&old_dt) < t0 - 60);
    EXPECT(ats_datetime_to_seconds(&recent_dt) >= t0 - 60);
}

int main(void)
{
    test_event_fixture();
    test_register_18_example();
    test_encode_is_exact_inverse_of_decode();
    test_encode_truncates_odd_seconds();
    test_encode_always_sets_flag();
    test_to_seconds_orders_correctly();
    test_to_seconds_exact_delta();
    test_to_seconds_crosses_month_and_year();
    test_backlog_cutoff_arithmetic();
    return test_summary("test_ats_datetime");
}
