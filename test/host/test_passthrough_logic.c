/* Host tests for passthrough_logic.c -- the two decision rules the design notes
 * pulled out of passthrough.c specifically so they could be tested
 * without a real socket (that module's own header comment: "I/O-only, no
 * host stub"). ats_passthrough_send_all() is exercised against a fake
 * sender that plays back a scripted sequence of per-call results. */

#include "passthrough_logic.h"

#include <errno.h>
#include <string.h>

#include "test_util.h"

/* ---- fake sender: a scripted sequence of (n, errno) results, one per call ---- */

typedef struct {
    int n;
    int errno_val;
} fake_send_result_t;

typedef struct {
    const fake_send_result_t *results;
    size_t                    count;
    size_t                    calls;
    size_t                    requested_lens[8]; /* `len` passed on each call, in order -- proves a short write resumes with the correct remainder, not the original length again */
    const uint8_t            *requested_ptrs[8]; /* `data` passed on each call -- proves the offset advances by exactly what the previous call reported sent */
} fake_sender_t;

static int fake_send_fn(void *ctx, const uint8_t *data, size_t len, int *errno_out)
{
    fake_sender_t *f = ctx;
    EXPECT(f->calls < f->count);
    EXPECT(f->calls < sizeof(f->requested_lens) / sizeof(f->requested_lens[0]));
    f->requested_lens[f->calls] = len;
    f->requested_ptrs[f->calls] = data;
    const fake_send_result_t *r = &f->results[f->calls];
    f->calls++;
    if (r->n < 0) {
        *errno_out = r->errno_val;
    }
    return r->n;
}

static void test_send_all_single_write(void)
{
    fake_send_result_t results[] = { { .n = 5 } };
    fake_sender_t f = { .results = results, .count = 1 };
    uint8_t data[5] = { 1, 2, 3, 4, 5 };

    bool timed_out = true; /* deliberately wrong initial value -- must be reset to false on success */
    int  errno_val = -999;
    bool ok = ats_passthrough_send_all(fake_send_fn, &f, data, sizeof(data), &timed_out, &errno_val);

    EXPECT(ok == true);
    EXPECT(timed_out == false);
    EXPECT_EQ_U(errno_val, 0);
    EXPECT_EQ_U(f.calls, 1);
}

static void test_send_all_short_write_resumes(void)
{
    /* 10 bytes total: first call only manages 4 (a short write), second
     * call finishes the remaining 6 -- the loop must resume from offset 4,
     * not restart or drop the first 4 bytes. */
    fake_send_result_t results[] = { { .n = 4 }, { .n = 6 } };
    fake_sender_t f = { .results = results, .count = 2 };
    uint8_t data[10];
    memset(data, 0xAB, sizeof(data));

    bool ok = ats_passthrough_send_all(fake_send_fn, &f, data, sizeof(data), NULL, NULL);

    EXPECT(ok == true);
    EXPECT_EQ_U(f.calls, 2);
    EXPECT_EQ_U(f.requested_lens[0], 10); /* first call always asks for everything remaining */
    EXPECT_EQ_U(f.requested_ptrs[0], data);
    EXPECT_EQ_U(f.requested_lens[1], 6); /* second call asks for the 6 bytes still outstanding, not 10 again */
    EXPECT_EQ_U(f.requested_ptrs[1], data + 4); /* and starts 4 bytes into the buffer, where the short write left off */
}

static void test_send_all_many_short_writes(void)
{
    /* One byte at a time, five calls -- the pathological end of "short
     * write is normal", still must not be treated as an error. */
    fake_send_result_t results[] = { { .n = 1 }, { .n = 1 }, { .n = 1 }, { .n = 1 }, { .n = 1 } };
    fake_sender_t f = { .results = results, .count = 5 };
    uint8_t data[5] = { 0 };

    bool ok = ats_passthrough_send_all(fake_send_fn, &f, data, sizeof(data), NULL, NULL);

    EXPECT(ok == true);
    EXPECT_EQ_U(f.calls, 5);
}

static void test_send_all_real_error_stops_immediately(void)
{
    /* A real error (ECONNRESET, not EAGAIN/EWOULDBLOCK) after a partial
     * write -- must stop immediately, report failure, and NOT set timed_out. */
    fake_send_result_t results[] = { { .n = 3 }, { .n = -1, .errno_val = 104 /* ECONNRESET on Linux; value itself is irrelevant to the test */ } };
    fake_sender_t f = { .results = results, .count = 2 };
    uint8_t data[10] = { 0 };

    bool timed_out = true;
    int  errno_val = 0;
    bool ok = ats_passthrough_send_all(fake_send_fn, &f, data, sizeof(data), &timed_out, &errno_val);

    EXPECT(ok == false);
    EXPECT(timed_out == false);
    EXPECT_EQ_U(errno_val, 104);
    EXPECT_EQ_U(f.calls, 2); /* did not retry past the real error */
}

static void test_send_all_timeout_reported_distinctly(void)
{
    fake_send_result_t results[] = { { .n = -1, .errno_val = EAGAIN } };
    fake_sender_t f = { .results = results, .count = 1 };
    uint8_t data[1] = { 0 };

    bool timed_out = false;
    int  errno_val = 0;
    bool ok = ats_passthrough_send_all(fake_send_fn, &f, data, sizeof(data), &timed_out, &errno_val);

    EXPECT(ok == false);
    EXPECT(timed_out == true); /* the one thing that distinguishes "wedged client" from "real error" for the caller's stats */
    EXPECT_EQ_U(errno_val, EAGAIN);
}

#if EWOULDBLOCK != EAGAIN
static void test_send_all_ewouldblock_also_a_timeout(void)
{
    fake_send_result_t results[] = { { .n = -1, .errno_val = EWOULDBLOCK } };
    fake_sender_t f = { .results = results, .count = 1 };
    uint8_t data[1] = { 0 };

    bool timed_out = false;
    bool ok = ats_passthrough_send_all(fake_send_fn, &f, data, sizeof(data), &timed_out, NULL);

    EXPECT(ok == false);
    EXPECT(timed_out == true);
}
#endif

static void test_send_all_zero_length_is_trivially_ok(void)
{
    fake_send_result_t results[1]; /* unused -- fake_send_fn must never be called for len 0 */
    fake_sender_t f = { .results = results, .count = 0 };

    bool ok = ats_passthrough_send_all(fake_send_fn, &f, NULL, 0, NULL, NULL);

    EXPECT(ok == true);
    EXPECT_EQ_U(f.calls, 0);
}

static void test_send_all_null_out_params_optional(void)
{
    /* Every caller in passthrough.c passes real pointers, but the contract
     * allows NULL (main.c-style optional-output convention elsewhere in
     * this codebase) -- must not crash. */
    fake_send_result_t results[] = { { .n = -1, .errno_val = EAGAIN } };
    fake_sender_t f = { .results = results, .count = 1 };
    uint8_t data[1] = { 0 };

    bool ok = ats_passthrough_send_all(fake_send_fn, &f, data, sizeof(data), NULL, NULL);
    EXPECT(ok == false);
}

/* ---- ats_passthrough_should_skip_rearm_window() ---- */

static void test_skip_rearm_window_boot_always_false(void)
{
    EXPECT(ats_passthrough_should_skip_rearm_window(true, 0) == false);
    EXPECT(ats_passthrough_should_skip_rearm_window(true, 1) == false);
    EXPECT(ats_passthrough_should_skip_rearm_window(true, 1000000) == false);
}

static void test_skip_rearm_window_zero_bytes_skips(void)
{
    EXPECT(ats_passthrough_should_skip_rearm_window(false, 0) == true);
}

static void test_skip_rearm_window_any_bytes_does_not_skip(void)
{
    EXPECT(ats_passthrough_should_skip_rearm_window(false, 1) == false);
    EXPECT(ats_passthrough_should_skip_rearm_window(false, 6) == false); /* e.g. Titan's open-connection command length */
    EXPECT(ats_passthrough_should_skip_rearm_window(false, 4294967295u) == false);
}

/* ---- ats_passthrough_client_idle_expired() -- the 2026-08-18 half-open
 * client fix. Small function, but it is the one that decides whether a
 * connection the installer is actually using gets dropped, so the boundary
 * and the fail-safe cases are worth pinning down. ---- */

#define IDLE_LIMIT (15 * 60 * 1000)

static void test_client_idle_fresh_connection_not_expired(void)
{
    EXPECT(ats_passthrough_client_idle_expired(1000, 1000, IDLE_LIMIT) == false);
}

static void test_client_idle_below_limit_not_expired(void)
{
    EXPECT(ats_passthrough_client_idle_expired(1000 + IDLE_LIMIT - 1, 1000, IDLE_LIMIT) == false);
}

static void test_client_idle_exactly_at_limit_expires(void)
{
    EXPECT(ats_passthrough_client_idle_expired(1000 + IDLE_LIMIT, 1000, IDLE_LIMIT) == true);
}

static void test_client_idle_past_limit_expires(void)
{
    EXPECT(ats_passthrough_client_idle_expired(1000 + IDLE_LIMIT + 60000, 1000, IDLE_LIMIT) == true);
}

/* esp_timer_get_time() is monotonic since boot, so this should not happen --
 * but the check must fail safe (keep the client) rather than drop a live
 * session if it ever does. */
static void test_client_idle_negative_elapsed_fails_safe(void)
{
    EXPECT(ats_passthrough_client_idle_expired(1000, 5000, IDLE_LIMIT) == false);
}

static void test_client_idle_zero_or_negative_limit_disables(void)
{
    EXPECT(ats_passthrough_client_idle_expired(1000000000, 0, 0) == false);
    EXPECT(ats_passthrough_client_idle_expired(1000000000, 0, -1) == false);
}

/* 64-bit throughout: a device left in passthrough for weeks must not wrap
 * into a spurious drop (or a spurious keep) at the 32-bit millisecond
 * boundary, ~49.7 days. */
static void test_client_idle_beyond_32bit_ms(void)
{
    int64_t past_wrap = 5000000000LL; /* ~57.9 days of uptime in ms */
    EXPECT(ats_passthrough_client_idle_expired(past_wrap + 1000, past_wrap, IDLE_LIMIT) == false);
    EXPECT(ats_passthrough_client_idle_expired(past_wrap + IDLE_LIMIT, past_wrap, IDLE_LIMIT) == true);
}

int main(void)
{
    test_send_all_single_write();
    test_send_all_short_write_resumes();
    test_send_all_many_short_writes();
    test_send_all_real_error_stops_immediately();
    test_send_all_timeout_reported_distinctly();
#if EWOULDBLOCK != EAGAIN
    test_send_all_ewouldblock_also_a_timeout();
#endif
    test_send_all_zero_length_is_trivially_ok();
    test_send_all_null_out_params_optional();

    test_skip_rearm_window_boot_always_false();
    test_skip_rearm_window_zero_bytes_skips();
    test_skip_rearm_window_any_bytes_does_not_skip();

    test_client_idle_fresh_connection_not_expired();
    test_client_idle_below_limit_not_expired();
    test_client_idle_exactly_at_limit_expires();
    test_client_idle_past_limit_expires();
    test_client_idle_negative_elapsed_fails_safe();
    test_client_idle_zero_or_negative_limit_disables();
    test_client_idle_beyond_32bit_ms();

    return test_summary("test_passthrough_logic");
}
