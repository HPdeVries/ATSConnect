/* panel_clock.c's own protocol logic, driven with a
 * synthetic wall-clock callback and synthetic ats_frame_t responses -- same
 * style as test_panel_poll.c/test_panel_events.c, for the same reason
 * (framing is already covered elsewhere).
 *
 * Covers: the two-phase READ (CMD 0x25 Mode A register 0x18) then WRITE
 * (CMD 0x18) sequence, the skew measurement and its sign convention, the
 * "read failed -- still write, skew just stays unknown" fallback, the
 * 3-attempt retry per phase using the SAME latched value (not a fresh
 * now_cb() read), the ok/give-up result callback, and the 24h reschedule.
 */

#include <string.h>

#include "ats_frame.h"
#include "panel_clock.h"
#include "test_util.h"

typedef struct {
    unsigned count;
    uint8_t  last[ATS_MAX_FRAME_LEN];
    size_t   last_len;
} send_log_t;

static void stub_write(void *ctx, const uint8_t *buf, size_t len)
{
    send_log_t *log = (send_log_t *)ctx;
    log->count++;
    size_t n = (len < sizeof(log->last)) ? len : sizeof(log->last);
    memcpy(log->last, buf, n);
    log->last_len = n;
}

typedef struct {
    bool     available;
    unsigned calls;
    ats_datetime_t value;
} now_stub_t;

static bool stub_now(void *ctx, ats_datetime_t *out)
{
    now_stub_t *n = (now_stub_t *)ctx;
    n->calls++;
    if (!n->available) {
        return false;
    }
    *out = n->value;
    return true;
}

typedef struct {
    unsigned       count;
    bool           last_ok;
    ats_datetime_t last_written;
    bool           last_skew_known;
    int32_t        last_skew_seconds;
} result_log_t;

static void capture_result(void *ctx, bool ok, const ats_datetime_t *written, bool skew_known, int32_t skew_seconds)
{
    result_log_t *log = (result_log_t *)ctx;
    log->count++;
    log->last_ok = ok;
    log->last_written = *written;
    log->last_skew_known = skew_known;
    log->last_skew_seconds = skew_seconds;
}

static void setup(ats_panel_clock_t *c, ats_panel_cmd_t *cmd, send_log_t *log,
                   now_stub_t *now, result_log_t *result, bool enabled)
{
    ats_panel_cmd_init(cmd);
    memset(log, 0, sizeof(*log));
    memset(now, 0, sizeof(*now));
    memset(result, 0, sizeof(*result));
    ats_panel_transport_t transport = { .ctx = log, .write = stub_write };
    ats_panel_clock_init(c, 0x60, &transport, cmd, enabled, stub_now, now, capture_result, result);
}

/* Mirrors panel_session.c's READY-tick dispatch for this module alone. */
static void tick_with_timeout_routing(ats_panel_clock_t *c, int64_t now_ms)
{
    bool owned = ats_panel_clock_is_waiting(c);
    if (ats_panel_cmd_check_timeout(c->cmd, now_ms) && owned) {
        ats_panel_clock_on_timeout(c, now_ms);
    }
    ats_panel_clock_tick(c, now_ms);
}

static int64_t run_until_send(ats_panel_clock_t *c, send_log_t *log, int64_t t, int64_t step, int64_t max_ms)
{
    unsigned start_count = log->count;
    int64_t elapsed = 0;
    while (log->count == start_count && elapsed < max_ms) {
        t += step;
        elapsed += step;
        ats_panel_clock_tick(c, t);
    }
    return t;
}

static void feed_ack(ats_panel_clock_t *c, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = false;
    f.seq = 0;
    f.type = ATS_TYPE_ACK;
    ats_panel_clock_on_frame(c, &f, now_ms);
}

/* Mirrors the exact `CMD 0x18` register-read reply shape panel_events.c
 * already relies on for its own t0 fetch. */
static void feed_time_read(ats_panel_clock_t *c, uint16_t date_raw, uint16_t time_raw, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = true;
    f.seq = 0;
    f.cmd = 0x18;
    f.payload[0] = (uint8_t)(date_raw & 0xFF);
    f.payload[1] = (uint8_t)(date_raw >> 8);
    f.payload[2] = (uint8_t)(time_raw & 0xFF);
    f.payload[3] = (uint8_t)(time_raw >> 8);
    f.len = 4;
    ats_panel_clock_on_frame(c, &f, now_ms);
}

static void test_disabled_never_sends(void)
{
    ats_panel_clock_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    now_stub_t now;
    result_log_t result;
    setup(&c, &cmd, &log, &now, &result, false);
    now.available = true;
    now.value = (ats_datetime_t){ 2026, 8, 14, 12, 0, 0, false };

    for (int64_t t = 0; t <= 100000; t += 500) {
        ats_panel_clock_tick(&c, t);
    }
    EXPECT_EQ_U(log.count, 0);
    EXPECT_EQ_U(now.calls, 0); /* not even consulted -- disabled short-circuits before that */
}

static void test_waits_for_trusted_time_without_consuming_slot(void)
{
    ats_panel_clock_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    now_stub_t now;
    result_log_t result;
    setup(&c, &cmd, &log, &now, &result, true);
    now.available = false;

    for (int64_t t = 0; t <= 5000; t += 500) {
        ats_panel_clock_tick(&c, t);
    }
    EXPECT_EQ_U(log.count, 0);
    EXPECT(now.calls > 0); /* it DOES keep checking each tick */
    EXPECT(!ats_panel_cmd_is_busy(&cmd)); /* but never claims the queue while unknown */

    now.available = true;
    now.value = (ats_datetime_t){ 2026, 8, 14, 12, 0, 0, false };
    int64_t t = run_until_send(&c, &log, 5000, 500, 5000);
    EXPECT_EQ_U(log.count, 1); /* the READ, phase 1 */
    (void)t;
}

static void test_read_then_write_payload_shapes(void)
{
    ats_panel_clock_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    now_stub_t now;
    result_log_t result;
    setup(&c, &cmd, &log, &now, &result, true);
    now.available = true;
    /* flag deliberately given as false here -- panel_clock.c must force it
     * true before writing regardless. */
    now.value = (ats_datetime_t){ 2026, 8, 14, 19, 1, 42, false };

    int64_t t = run_until_send(&c, &log, 0, 200, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[3], 0x25); /* CMD -- generic table/register read */
    EXPECT_EQ_U(log.last[4], 1);    /* LEN */
    EXPECT_EQ_U(log.last[5], 0x18); /* Mode A register selector */
    EXPECT(ats_panel_cmd_is_busy(&cmd));

    /* Panel's OLD clock read back as exactly the value about to be written
     * -- zero drift is a valid, boring case, checked separately below with
     * a nonzero one. */
    uint16_t old_date, old_time;
    ats_datetime_encode(&now.value, &old_date, &old_time); /* flag doesn't matter for this read */
    feed_time_read(&c, old_date, old_time, t);

    t = run_until_send(&c, &log, t, 200, 2000);
    EXPECT_EQ_U(log.count, 2);
    EXPECT_EQ_U(log.last[3], 0x18); /* CMD -- the actual write */
    EXPECT_EQ_U(log.last[4], 4);    /* LEN */

    uint16_t date_raw, time_raw;
    ats_datetime_t forced = now.value;
    forced.flag = true;
    ats_datetime_encode(&forced, &date_raw, &time_raw);
    EXPECT_EQ_U(log.last[5], date_raw & 0xFF);
    EXPECT_EQ_U(log.last[6], date_raw >> 8);
    EXPECT_EQ_U(log.last[7], time_raw & 0xFF);
    EXPECT_EQ_U(log.last[8], time_raw >> 8);
    EXPECT((date_raw >> 15) & 0x01); /* bit 15 set even though now.value.flag was false */
}

static void test_skew_sign_and_magnitude(void)
{
    ats_panel_clock_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    now_stub_t now;
    result_log_t result;
    setup(&c, &cmd, &log, &now, &result, true);
    now.available = true;
    now.value = (ats_datetime_t){ 2026, 8, 14, 12, 0, 0, false }; /* the TRUE time */

    int64_t t = run_until_send(&c, &log, 0, 200, 2000);

    /* Panel's own clock reads 90 seconds AHEAD of true time. */
    ats_datetime_t panel_old = { 2026, 8, 14, 12, 1, 30, true };
    uint16_t date_raw, time_raw;
    ats_datetime_encode(&panel_old, &date_raw, &time_raw);
    feed_time_read(&c, date_raw, time_raw, t);

    t = run_until_send(&c, &log, t, 200, 2000); /* the write */
    feed_ack(&c, t);

    EXPECT_EQ_U(result.count, 1);
    EXPECT(result.last_ok);
    EXPECT(result.last_skew_known);
    EXPECT_EQ_U(result.last_skew_seconds, 90); /* positive -- panel was running fast */
}

static void test_skew_negative_when_panel_behind(void)
{
    ats_panel_clock_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    now_stub_t now;
    result_log_t result;
    setup(&c, &cmd, &log, &now, &result, true);
    now.available = true;
    now.value = (ats_datetime_t){ 2026, 8, 14, 12, 5, 0, false };

    int64_t t = run_until_send(&c, &log, 0, 200, 2000);

    ats_datetime_t panel_old = { 2026, 8, 14, 12, 4, 0, true }; /* 60s behind */
    uint16_t date_raw, time_raw;
    ats_datetime_encode(&panel_old, &date_raw, &time_raw);
    feed_time_read(&c, date_raw, time_raw, t);

    t = run_until_send(&c, &log, t, 200, 2000);
    feed_ack(&c, t);

    EXPECT(result.last_skew_known);
    EXPECT_EQ_U(result.last_skew_seconds < 0, 1);
    EXPECT_EQ_U(-result.last_skew_seconds, 60);
}

static void test_read_timeout_still_writes_with_skew_unknown(void)
{
    ats_panel_clock_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    now_stub_t now;
    result_log_t result;
    setup(&c, &cmd, &log, &now, &result, true);
    now.available = true;
    now.value = (ats_datetime_t){ 2026, 8, 14, 12, 0, 0, false };

    int64_t t = run_until_send(&c, &log, 0, 200, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[3], 0x25); /* the read */

    /* The read never answers -- 3 attempts, then the write must still go
     * out (that's the whole point: don't let a broken read block the
     * actual clock correction). */
    int64_t elapsed = 0;
    while (log.count < 4 && elapsed < 30000) {
        t += 200;
        elapsed += 200;
        tick_with_timeout_routing(&c, t);
    }
    EXPECT_EQ_U(log.count, 4); /* 3 read attempts + the write */
    EXPECT_EQ_U(log.last[3], 0x18); /* the write finally went out */
    EXPECT(elapsed >= 2 * 5000); /* proves the read's own retries actually elapsed */

    feed_ack(&c, t);
    EXPECT_EQ_U(result.count, 1);
    EXPECT(result.last_ok);
    EXPECT(!result.last_skew_known); /* read never answered -- honestly unknown, not zero */
}

static void test_write_timeout_retries_same_value_then_gives_up(void)
{
    ats_panel_clock_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    now_stub_t now;
    result_log_t result;
    setup(&c, &cmd, &log, &now, &result, true);
    now.available = true;
    now.value = (ats_datetime_t){ 2026, 8, 14, 12, 0, 0, false };

    int64_t t = run_until_send(&c, &log, 0, 200, 2000); /* read sent */
    unsigned calls_after_read_sent = now.calls;

    ats_datetime_t panel_old = now.value; /* zero skew, keeps this test focused on the write retries */
    uint16_t date_raw, time_raw;
    ats_datetime_encode(&panel_old, &date_raw, &time_raw);
    feed_time_read(&c, date_raw, time_raw, t);

    t = run_until_send(&c, &log, t, 200, 2000); /* write sent, attempt 1 */
    EXPECT_EQ_U(log.count, 2);

    /* Write never ACKed -- 3 attempts total (this first one plus 2
     * retries), then give up. */
    int64_t elapsed = 0;
    while (result.count == 0 && elapsed < 30000) {
        t += 200;
        elapsed += 200;
        tick_with_timeout_routing(&c, t);
    }
    EXPECT_EQ_U(log.count, 4); /* 1 read + 3 write attempts */
    EXPECT_EQ_U(result.count, 1);
    EXPECT(!result.last_ok);
    EXPECT(result.last_skew_known); /* the read DID succeed -- only the write failed */
    EXPECT_EQ_U(result.last_skew_seconds, 0);
    EXPECT(elapsed >= 2 * 5000);

    /* now_cb must NOT have been called again for any of this -- every
     * retried write reuses the value latched at the very first tick. */
    EXPECT_EQ_U(now.calls, calls_after_read_sent);

    EXPECT(c.due_ms >= t + (24LL * 60 * 60 * 1000) - 30000); /* still reschedules, not stuck retrying */
}

static void test_does_not_send_while_queue_busy_elsewhere(void)
{
    ats_panel_clock_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    now_stub_t now;
    result_log_t result;
    setup(&c, &cmd, &log, &now, &result, true);
    now.available = true;
    now.value = (ats_datetime_t){ 2026, 8, 14, 12, 0, 0, false };

    ats_panel_cmd_claim(&cmd, 0, 0, 5000); /* something else (e.g. keepalive) owns the slot */
    for (int64_t t = 0; t <= 2000; t += 200) {
        ats_panel_clock_tick(&c, t);
    }
    EXPECT_EQ_U(log.count, 0);

    ats_panel_cmd_release(&cmd);
    run_until_send(&c, &log, 2000, 200, 2000);
    EXPECT_EQ_U(log.count, 1);
}

int main(void)
{
    test_disabled_never_sends();
    test_waits_for_trusted_time_without_consuming_slot();
    test_read_then_write_payload_shapes();
    test_skew_sign_and_magnitude();
    test_skew_negative_when_panel_behind();
    test_read_timeout_still_writes_with_skew_unknown();
    test_write_timeout_retries_same_value_then_gives_up();
    test_does_not_send_while_queue_busy_elsewhere();
    return test_summary("test_panel_clock");
}
