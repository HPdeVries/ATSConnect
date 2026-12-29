/* panel_control.c's own protocol logic, driven with
 * synthetic ats_frame_t responses -- same style as test_panel_clock.c/
 * test_panel_poll.c (framing itself is already covered elsewhere).
 *
 * Covers: the exact wire payload for each of the four actions (the design notes
 *  arm/disarm, the design notes bypass/unbypass), FIFO ordering across
 * multiple queued requests, a full queue rejecting a fifth enqueue, the
 * plain-ACK success path, the TYPE_CMD_REJECTED immediate-failure path
 * (not waiting out a timeout), the 3-attempt timeout retry then give-up,
 * and that this module never sends while something else owns the shared
 * queue.
 */

#include <string.h>

#include "ats_frame.h"
#include "panel_control.h"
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
    unsigned              count;
    ats_control_action_t  last_action;
    uint16_t              last_target;
    bool                  last_ok;
    int8_t                last_user_idx;
} result_log_t;

static void capture_result(void *ctx, ats_control_action_t action, uint16_t target, bool ok, int8_t user_idx)
{
    result_log_t *log = (result_log_t *)ctx;
    log->count++;
    log->last_action = action;
    log->last_target = target;
    log->last_ok = ok;
    log->last_user_idx = user_idx;
}

static void setup(ats_panel_control_t *c, ats_panel_cmd_t *cmd, send_log_t *log, result_log_t *result)
{
    ats_panel_cmd_init(cmd);
    memset(log, 0, sizeof(*log));
    memset(result, 0, sizeof(*result));
    ats_panel_transport_t transport = { .ctx = log, .write = stub_write };
    ats_panel_control_init(c, 0x60, &transport, cmd, capture_result, result);
}

/* Mirrors panel_session.c's READY-tick dispatch for this module alone. */
static void tick_with_timeout_routing(ats_panel_control_t *c, int64_t now_ms)
{
    bool owned = ats_panel_control_is_waiting(c);
    if (ats_panel_cmd_check_timeout(c->cmd, now_ms) && owned) {
        ats_panel_control_on_timeout(c, now_ms);
    }
    ats_panel_control_tick(c, now_ms);
}

static int64_t run_until_send(ats_panel_control_t *c, send_log_t *log, int64_t t, int64_t step, int64_t max_ms)
{
    unsigned start_count = log->count;
    int64_t elapsed = 0;
    while (log->count == start_count && elapsed < max_ms) {
        t += step;
        elapsed += step;
        ats_panel_control_tick(c, t);
    }
    return t;
}

static void feed_ack(ats_panel_control_t *c, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = false;
    f.seq = 0;
    f.type = ATS_TYPE_ACK;
    ats_panel_control_on_frame(c, &f, now_ms);
}

static void feed_rejected(ats_panel_control_t *c, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = false;
    f.seq = 0;
    f.type = ATS_TYPE_CMD_REJECTED;
    ats_panel_control_on_frame(c, &f, now_ms);
}

static void test_arm_payload_shape(void)
{
    ats_panel_control_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    result_log_t result;
    setup(&c, &cmd, &log, &result);

    EXPECT(ats_panel_control_enqueue_arm(&c, 3, 2)); /* user_idx=2 -- opaque, this module never interprets it */
    int64_t t = run_until_send(&c, &log, 0, 200, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[3], 0x02); /* CMD */
    EXPECT_EQ_U(log.last[4], 2);    /* LEN */
    EXPECT_EQ_U(log.last[5], 0x09); /* ACTION -- arm */
    EXPECT_EQ_U(log.last[6], 3);    /* AREA */

    feed_ack(&c, t);
    EXPECT_EQ_U(result.count, 1);
    EXPECT(result.last_ok);
    EXPECT_EQ_U(result.last_action, ATS_CONTROL_ARM);
    EXPECT_EQ_U(result.last_target, 3);
    EXPECT_EQ_U((unsigned)result.last_user_idx, 2); /* echoed back unchanged */
}

static void test_disarm_payload_shape(void)
{
    ats_panel_control_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    result_log_t result;
    setup(&c, &cmd, &log, &result);

    EXPECT(ats_panel_control_enqueue_disarm(&c, 7, -1));
    run_until_send(&c, &log, 0, 200, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[3], 0x02);
    EXPECT_EQ_U(log.last[4], 2);
    EXPECT_EQ_U(log.last[5], 0x05); /* ACTION -- disarm */
    EXPECT_EQ_U(log.last[6], 7);
}

static void test_bypass_payload_shape(void)
{
    ats_panel_control_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    result_log_t result;
    setup(&c, &cmd, &log, &result);

    EXPECT(ats_panel_control_enqueue_bypass(&c, 0x0104, -1)); /* zone 260, exercises the 16-bit split */
    run_until_send(&c, &log, 0, 200, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[3], 0x02);
    EXPECT_EQ_U(log.last[4], 3);    /* LEN -- one more byte than arm/disarm */
    EXPECT_EQ_U(log.last[5], 0x03); /* ACTION -- bypass */
    EXPECT_EQ_U(log.last[6], 0x04); /* ZONE_LO */
    EXPECT_EQ_U(log.last[7], 0x01); /* ZONE_HI */
}

static void test_unbypass_payload_shape(void)
{
    ats_panel_control_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    result_log_t result;
    setup(&c, &cmd, &log, &result);

    EXPECT(ats_panel_control_enqueue_unbypass(&c, 4, -1));
    run_until_send(&c, &log, 0, 200, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[4], 3);
    EXPECT_EQ_U(log.last[5], 0x04); /* ACTION -- unbypass */
    EXPECT_EQ_U(log.last[6], 4);
    EXPECT_EQ_U(log.last[7], 0);
}

/* Output SET/RESET -- CMD 0x03, NOT the shared CMD 0x02
 * the four tests above cover. Byte shapes cross-checked against the design's
 * own worked example (`03 02 [CC] [OUT]`). */
static void test_output_set_payload_shape(void)
{
    ats_panel_control_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    result_log_t result;
    setup(&c, &cmd, &log, &result);

    EXPECT(ats_panel_control_enqueue_output_set(&c, 3, -1));
    run_until_send(&c, &log, 0, 200, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[3], 0x03); /* CMD -- output control, distinct from 0x02 */
    EXPECT_EQ_U(log.last[4], 2);    /* LEN */
    EXPECT_EQ_U(log.last[5], 0x02); /* CC -- SET */
    EXPECT_EQ_U(log.last[6], 3);    /* OUT */
}

static void test_output_reset_payload_shape(void)
{
    ats_panel_control_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    result_log_t result;
    setup(&c, &cmd, &log, &result);

    EXPECT(ats_panel_control_enqueue_output_reset(&c, 16, -1));
    run_until_send(&c, &log, 0, 200, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[3], 0x03);
    EXPECT_EQ_U(log.last[4], 2);
    EXPECT_EQ_U(log.last[5], 0x01); /* CC -- RESET */
    EXPECT_EQ_U(log.last[6], 16);

    feed_ack(&c, 200);
    EXPECT_EQ_U(result.count, 1);
    EXPECT(result.last_ok);
    EXPECT_EQ_U(result.last_action, ATS_CONTROL_OUTPUT_RESET);
    EXPECT_EQ_U(result.last_target, 16);
}

static void test_fifo_order_across_multiple_requests(void)
{
    ats_panel_control_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    result_log_t result;
    setup(&c, &cmd, &log, &result);

    EXPECT(ats_panel_control_enqueue_arm(&c, 1, -1));
    EXPECT(ats_panel_control_enqueue_arm(&c, 2, -1));
    EXPECT(ats_panel_control_enqueue_disarm(&c, 3, -1));

    int64_t t = run_until_send(&c, &log, 0, 200, 2000);
    EXPECT_EQ_U(log.last[6], 1); /* area 1 first, in enqueue order */
    feed_ack(&c, t);
    EXPECT_EQ_U(result.count, 1);
    EXPECT_EQ_U(result.last_target, 1);

    t = run_until_send(&c, &log, t, 200, 2000);
    EXPECT_EQ_U(log.last[6], 2);
    feed_ack(&c, t);
    EXPECT_EQ_U(result.count, 2);
    EXPECT_EQ_U(result.last_target, 2);

    t = run_until_send(&c, &log, t, 200, 2000);
    EXPECT_EQ_U(log.last[5], 0x05); /* disarm */
    EXPECT_EQ_U(log.last[6], 3);
    feed_ack(&c, t);
    EXPECT_EQ_U(result.count, 3);
    EXPECT_EQ_U(result.last_target, 3);
}

static void test_queue_full_rejects_enqueue(void)
{
    ats_panel_control_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    result_log_t result;
    setup(&c, &cmd, &log, &result);

    for (unsigned i = 0; i < ATS_CONTROL_QUEUE_LEN; i++) {
        EXPECT(ats_panel_control_enqueue_arm(&c, (uint8_t)(i + 1), -1));
    }
    EXPECT(!ats_panel_control_enqueue_arm(&c, 99, -1)); /* one too many */
    EXPECT_EQ_U(result.count, 0); /* a rejected enqueue never fires the result callback */
}

static void test_rejected_is_immediate_failure_not_a_timeout(void)
{
    ats_panel_control_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    result_log_t result;
    setup(&c, &cmd, &log, &result);

    EXPECT(ats_panel_control_enqueue_arm(&c, 5, -1));
    int64_t t = run_until_send(&c, &log, 0, 200, 2000);
    EXPECT_EQ_U(log.count, 1); /* exactly one attempt sent -- no retries happened */

    feed_rejected(&c, t);
    EXPECT_EQ_U(result.count, 1);
    EXPECT(!result.last_ok);
    EXPECT_EQ_U(result.last_action, ATS_CONTROL_ARM);
    EXPECT_EQ_U(result.last_target, 5);
    EXPECT(!ats_panel_cmd_is_busy(&cmd)); /* claim released immediately, not left to time out */
}

static void test_timeout_retries_then_gives_up_and_moves_on(void)
{
    ats_panel_control_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    result_log_t result;
    setup(&c, &cmd, &log, &result);

    EXPECT(ats_panel_control_enqueue_arm(&c, 1, -1));
    EXPECT(ats_panel_control_enqueue_arm(&c, 2, -1));

    int64_t t = 0;
    int64_t elapsed = 0;
    /* Area 1 never answers -- 3 attempts, then give up on it. */
    while (result.count == 0 && elapsed < 30000) {
        t += 200;
        elapsed += 200;
        tick_with_timeout_routing(&c, t);
    }
    EXPECT_EQ_U(log.count, 3); /* 3 attempts for area 1 */
    EXPECT_EQ_U(result.count, 1);
    EXPECT(!result.last_ok);
    EXPECT_EQ_U(result.last_target, 1);
    EXPECT(elapsed >= 2 * 5000); /* proves the retries actually elapsed, not a fluke */

    /* Area 2 must still get its turn -- one bad request doesn't stall the rest. */
    t = run_until_send(&c, &log, t, 200, 2000);
    EXPECT_EQ_U(log.count, 4);
    EXPECT_EQ_U(log.last[6], 2);
    feed_ack(&c, t);
    EXPECT_EQ_U(result.count, 2);
    EXPECT(result.last_ok);
    EXPECT_EQ_U(result.last_target, 2);
}

static void test_does_not_send_while_queue_busy_elsewhere(void)
{
    ats_panel_control_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    result_log_t result;
    setup(&c, &cmd, &log, &result);

    ats_panel_cmd_claim(&cmd, 0, 0, 5000); /* something else (e.g. an event ACK wait) owns the slot */
    EXPECT(ats_panel_control_enqueue_arm(&c, 1, -1));
    for (int64_t t = 0; t <= 2000; t += 200) {
        ats_panel_control_tick(&c, t);
    }
    EXPECT_EQ_U(log.count, 0);
    EXPECT(!ats_panel_control_owns_slot(&c));

    ats_panel_cmd_release(&cmd);
    run_until_send(&c, &log, 2000, 200, 2000);
    EXPECT_EQ_U(log.count, 1);
}

static void test_empty_queue_never_sends(void)
{
    ats_panel_control_t c;
    ats_panel_cmd_t cmd;
    send_log_t log;
    result_log_t result;
    setup(&c, &cmd, &log, &result);

    for (int64_t t = 0; t <= 5000; t += 200) {
        ats_panel_control_tick(&c, t);
    }
    EXPECT_EQ_U(log.count, 0);
    EXPECT(!ats_panel_control_owns_slot(&c));
}

int main(void)
{
    test_arm_payload_shape();
    test_disarm_payload_shape();
    test_bypass_payload_shape();
    test_unbypass_payload_shape();
    test_output_set_payload_shape();
    test_output_reset_payload_shape();
    test_fifo_order_across_multiple_requests();
    test_queue_full_rejects_enqueue();
    test_rejected_is_immediate_failure_not_a_timeout();
    test_timeout_retries_then_gives_up_and_moves_on();
    test_does_not_send_while_queue_busy_elsewhere();
    test_empty_queue_never_sends();
    return test_summary("test_panel_control");
}
