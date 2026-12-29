/* panel_events.c's own protocol logic, driven with
 * synthetic ats_frame_t responses -- same style as test_panel_discovery.c
 * and for the same reason (framing itself is already covered elsewhere).
 * Covers: plain and escaped DATA1 decode, the one-shot time-read used to
 * seed the backlog cutoff, the backlog rule itself,
 * TYPE 0x45 ending the backlog, and the ACK/queue-sharing state machine.
 *
 * The area-armed fixture is real captured event:
 * DATE 0xC90C / TIME 0x6DBD -> 2026-08-12 13:45:58,
 * DATA1=0x0B area-armed, resulting mask 0x0002, area 2 (DATA4).
 */

#include <string.h>

#include "ats_frame.h"
#include "panel_events.h"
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

static int64_t run_until_send(ats_panel_events_t *e, send_log_t *log, int64_t t, int64_t step, int64_t max_ms)
{
    unsigned start_count = log->count;
    int64_t elapsed = 0;
    while (log->count == start_count && elapsed < max_ms) {
        t += step;
        elapsed += step;
        ats_panel_events_tick(e, t);
    }
    return t;
}

/* Mirrors panel_session.c's READY-tick dispatch: ask events whether it
 * owns the slot, check the shared timeout once, route it back if so. */
static void tick_with_timeout_routing(ats_panel_events_t *e, int64_t now_ms)
{
    bool owned = ats_panel_events_is_waiting(e);
    if (ats_panel_cmd_check_timeout(e->cmd, now_ms) && owned) {
        ats_panel_events_on_timeout(e, now_ms);
    }
    ats_panel_events_tick(e, now_ms);
}

static const uint8_t kAreaArmedFixture[12] = {
    0x0C, 0xC9, 0xBD, 0x6D, 0x0B, 0x02, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
};

/* Zone change-of-state, DATA1=0x96 (zone-active/open), DATA2=zone 3 --
 * shape confirmed live 2026-08-15 against a real ATS3001 
 * ("zone 3: ... 69 96 03 00 00 00 00 00 00"), same DATE/TIME as
 * kAreaArmedFixture for convenience. */
static const uint8_t kZoneOpenFixture[12] = {
    0x0C, 0xC9, 0xBD, 0x6D, 0x96, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

/* Zone bypass, DATA1=0x06 (zone-inhibited), DATA2=zone 4 -- shape confirmed
 * 2026-08-05 against Titan ("TX 02 03 03 04 00 bypass
 * zone 4 -> event 06 04 00 ..."), same DATE/TIME as kAreaArmedFixture for
 * convenience. */
static const uint8_t kZoneBypassFixture[12] = {
    0x0C, 0xC9, 0xBD, 0x6D, 0x06, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

/* Zone-in-alarm / zone-alarm-restored, DATA1=0x00/0x02, DATA2=zone 3,
 * same DATE/TIME as the fixtures above for convenience.
 * the alarm-latch design's own reconciliation logic is what these two
 * exercise. */
static const uint8_t kZoneAlarmFixture[12] = {
    0x0C, 0xC9, 0xBD, 0x6D, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t kZoneAlarmRestoredFixture[12] = {
    0x0C, 0xC9, 0xBD, 0x6D, 0x02, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

/* Same "well over 60s before t0" trick as every existing backlog test here
 * (the design's 2-second time resolution -- a whole minute stays
 * clear of any rounding at the boundary). Factored out once, since D6's own
 * tests below need it four times. */
static void make_old_payload(const uint8_t *fixture, uint8_t *out)
{
    memcpy(out, fixture, 12);
    uint16_t old_time_raw = (uint16_t)((13u << 11) | (44u << 5) | (0u)); /* 13:44:00, t0 is 13:45:58 */
    out[2] = (uint8_t)(old_time_raw & 0xFF);
    out[3] = (uint8_t)(old_time_raw >> 8);
}

static void feed_event(ats_panel_events_t *e, const uint8_t *payload, uint8_t len, uint8_t seq, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = true;
    f.seq = seq;
    f.cmd = 0x0F;
    f.len = len;
    memcpy(f.payload, payload, len);
    ats_panel_events_on_frame(e, &f, now_ms);
}

static void feed_time_response(ats_panel_events_t *e, uint16_t date_raw, uint16_t time_raw, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = true;
    f.seq = 0;
    f.cmd = 0x18;
    f.len = 4;
    f.payload[0] = (uint8_t)(date_raw & 0xFF);
    f.payload[1] = (uint8_t)(date_raw >> 8);
    f.payload[2] = (uint8_t)(time_raw & 0xFF);
    f.payload[3] = (uint8_t)(time_raw >> 8);
    ats_panel_events_on_frame(e, &f, now_ms);
}

static void feed_batch_complete(ats_panel_events_t *e, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = false;
    f.seq = 0;
    f.type = ATS_TYPE_BATCH_COMPLETE;
    ats_panel_events_on_frame(e, &f, now_ms);
}

static void setup(ats_panel_events_t *e, ats_panel_cmd_t *cmd, ats_panel_model_t *model, send_log_t *log,
                   ats_panel_events_cb_t cb, void *cb_ctx)
{
    ats_panel_cmd_init(cmd);
    ats_model_init(model);
    memset(log, 0, sizeof(*log));
    ats_panel_transport_t transport = { .ctx = log, .write = stub_write };
    ats_panel_events_init(e, 0x60, &transport, cmd, model, cb, cb_ctx);
}

/* --- pure decode --- */

static void test_decode_plain_data1(void)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = true;
    f.cmd = 0x0F;
    f.len = sizeof(kAreaArmedFixture);
    memcpy(f.payload, kAreaArmedFixture, f.len);

    ats_decoded_event_t ev;
    ats_panel_events_decode_frame(&f, &ev);

    EXPECT_EQ_U(ev.timestamp.year, 2026);
    EXPECT_EQ_U(ev.timestamp.month, 8);
    EXPECT_EQ_U(ev.timestamp.day, 12);
    EXPECT_EQ_U(ev.timestamp.hour, 13);
    EXPECT_EQ_U(ev.timestamp.minute, 45);
    EXPECT_EQ_U(ev.timestamp.second, 58);
    EXPECT_EQ_U(ev.code, 0x0B);
    EXPECT_EQ_U(ev.params[0], 0x02); /* DATA2: mask low */
    EXPECT_EQ_U(ev.params[1], 0x00); /* DATA3: mask high */
    EXPECT_EQ_U(ev.params[2], 0x02); /* DATA4: area */
}

static void test_decode_escaped_data1(void)
{
    /* FF 48 -> change-of-state:management-software-connected */
    uint8_t payload[12] = { 0x0C, 0xC9, 0xBD, 0x6D, 0xFF, 0x48, 0, 0, 0, 0, 0, 0 };
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = true;
    f.cmd = 0x0F;
    f.len = sizeof(payload);
    memcpy(f.payload, payload, sizeof(payload));

    ats_decoded_event_t ev;
    ats_panel_events_decode_frame(&f, &ev);

    EXPECT_EQ_U(ev.code, 0xFF48);
}

/* --- callback capture helper for the state-machine tests --- */

typedef struct {
    unsigned count;
    ats_decoded_event_t last;
} event_log_t;

static void capture_event(void *ctx, const ats_decoded_event_t *ev)
{
    event_log_t *log = (event_log_t *)ctx;
    log->count++;
    log->last = *ev;
}

/* --- time fetch --- */

static void test_time_fetch_then_live_event_updates_model(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    ats_model_put_area_config(&model, 2, "Verdieping");

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[3], 0x25); /* CMD */
    EXPECT_EQ_U(log.last[4], 1);    /* LEN: mode A */
    EXPECT_EQ_U(log.last[5], 0x18); /* REG */

    /* Same timestamp as the event fixture -- makes the fixture read as
     * "at t0", unambiguously within the live window regardless of the
     * exact 60s arithmetic. */
    feed_time_response(&e, 0xC90C, 0x6DBD, t);
    EXPECT(e.time_known);
    EXPECT(!ats_panel_events_is_waiting(&e));

    feed_event(&e, kAreaArmedFixture, sizeof(kAreaArmedFixture), 7, t);
    EXPECT_EQ_U(evlog.count, 1);
    EXPECT(evlog.last.is_live);
    EXPECT_EQ_U(evlog.last.code, 0x0B);

    ats_model_area_t *a = ats_model_find_area(&model, 2);
    EXPECT(a != NULL);
    if (a) {
        EXPECT(a->armed);
    }

    /* The ACK must go out, echoing the event's own SEQ (7). */
    t = run_until_send(&e, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 2);
    EXPECT_EQ_U(log.last[1], ATS_TYPE_EVENT_ACK);
    EXPECT_EQ_U(log.last[2], 7);
}

static void test_time_fetch_gives_up_after_3_attempts(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&e, &cmd, &model, &log, NULL, NULL);

    int64_t t = 0;
    int64_t elapsed = 0;
    while (!e.time_fetch_given_up && elapsed < 60000) {
        t += 200;
        elapsed += 200;
        tick_with_timeout_routing(&e, t);
    }

    EXPECT(e.time_fetch_given_up);
    EXPECT(!e.time_known);
    /* 3 attempts x 5s timeout each, roughly -- proves the retries actually
     * ran rather than giving up immediately. */
    EXPECT(elapsed >= 3 * 5000);

    /* With no known clock, an event arriving before any 0x45 must be
     * treated conservatively as backlog -- the safe default,
 * never live just because we can't prove otherwise. */
    feed_event(&e, kAreaArmedFixture, sizeof(kAreaArmedFixture), 3, t);
    ats_model_area_t *a = ats_model_find_area(&model, 2);
    EXPECT(a == NULL); /* never configured in this test -- and never should be touched anyway */
}

/* --- backlog rule --- */

static void test_backlog_event_not_applied_but_still_acked(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    ats_model_put_area_config(&model, 2, "Verdieping");

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    feed_time_response(&e, 0xC90C, 0x6DBD, t); /* t0 = 2026-08-12 13:45:58 */

    /* An event stamped well over 60s before t0 -- the design's
     * 2-second time resolution, so use a whole minute earlier to stay
     * clear of any rounding at the boundary. */
    uint8_t old_payload[12];
    memcpy(old_payload, kAreaArmedFixture, sizeof(old_payload));
    /* TIME field: hour=13 minute=44 second=0 -> encode via the same
     * packing ats_datetime_decode reads. */
    uint16_t old_time_raw = (uint16_t)((13u << 11) | (44u << 5) | (0u));
    old_payload[2] = (uint8_t)(old_time_raw & 0xFF);
    old_payload[3] = (uint8_t)(old_time_raw >> 8);

    feed_event(&e, old_payload, sizeof(old_payload), 9, t);

    EXPECT_EQ_U(evlog.count, 1);
    EXPECT(!evlog.last.is_live);
    ats_model_area_t *a = ats_model_find_area(&model, 2);
    EXPECT(a != NULL);
    if (a) {
        EXPECT(!a->armed); /* untouched -- backlog must never mutate the model */
    }

    /* Still ACKed -- backlog classification must not affect flow control. */
    t = run_until_send(&e, &log, t, 50, 2000);
    EXPECT_EQ_U(log.last[1], ATS_TYPE_EVENT_ACK);
    EXPECT_EQ_U(log.last[2], 9);
}

static void test_batch_complete_ends_backlog(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    ats_model_put_area_config(&model, 2, "Verdieping");

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    feed_time_response(&e, 0xC90C, 0x6DBD, t);

    feed_batch_complete(&e, t);
    EXPECT(!e.backlog_active);

    /* Same "old" timestamp as the backlog test above -- but now that the
     * batch is complete, the design notes says everything after is live
     * regardless of timestamp. */
    uint8_t old_payload[12];
    memcpy(old_payload, kAreaArmedFixture, sizeof(old_payload));
    uint16_t old_time_raw = (uint16_t)((13u << 11) | (44u << 5) | (0u));
    old_payload[2] = (uint8_t)(old_time_raw & 0xFF);
    old_payload[3] = (uint8_t)(old_time_raw >> 8);

    feed_event(&e, old_payload, sizeof(old_payload), 11, t);
    EXPECT_EQ_U(evlog.count, 1);
    EXPECT(evlog.last.is_live);
    ats_model_area_t *a = ats_model_find_area(&model, 2);
    EXPECT(a != NULL);
    if (a) {
        EXPECT(a->armed);
    }
}

/* Back-to-back events must not each cost a full ATS_EVENTS_ACK_TIMEOUT_MS.
 * The panel sending the next event is itself the end of the post-ACK wait;
 * before this was implemented only TYPE 0x45 released the slot, so the
 * second ACK waited out the whole 5 s timeout. Timings below are the ones
 * measured on a real ATS3001 on 2026-08-14 (events 630 ms apart, ACKed
 * after 410 ms and 5000 ms). */
static void test_next_event_ends_the_ack_wait(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&e, &cmd, &model, &log, NULL, NULL);
    ats_model_put_area_config(&model, 2, "Verdieping");

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000); /* the one-shot time read */
    feed_time_response(&e, 0xC90C, 0x6DBD, t);

    feed_event(&e, kAreaArmedFixture, sizeof(kAreaArmedFixture), 0, t);
    t = run_until_send(&e, &log, t, 50, 2000);
    EXPECT_EQ_U(log.last[1], ATS_TYPE_EVENT_ACK);
    unsigned acks_so_far = log.count;
    int64_t first_ack_ms = t;

    /* Second event arrives while the first ACK's wait is still running. */
    t += 630;
    feed_event(&e, kAreaArmedFixture, sizeof(kAreaArmedFixture), 0, t);

    t = run_until_send(&e, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, acks_so_far + 1);
    EXPECT_EQ_U(log.last[1], ATS_TYPE_EVENT_ACK);
    /* Well inside the 5 s timeout the old code waited out. */
    EXPECT(t - first_ack_ms < 2000);
}

/* --- 0x96/0x97 zone change-of-state --- */

static void test_live_zone_change_of_state_updates_model(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    ats_model_put_zone_config(&model, 3, "Kitchen", 0x02, 0x0004, true);

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    feed_time_response(&e, 0xC90C, 0x6DBD, t);

    feed_event(&e, kZoneOpenFixture, sizeof(kZoneOpenFixture), 5, t);
    EXPECT_EQ_U(evlog.count, 1);
    EXPECT(evlog.last.is_live);
    EXPECT_EQ_U(evlog.last.code, 0x96);

    ats_model_zone_t *z = ats_model_find_zone(&model, 3);
    EXPECT(z != NULL);
    if (z) {
        EXPECT(z->open); /* 0x96 = zone-active = open */
    }

    /* 0x97 (zone-normal) right after must clear it back to closed. */
    uint8_t closed_payload[12];
    memcpy(closed_payload, kZoneOpenFixture, sizeof(closed_payload));
    closed_payload[4] = 0x97;
    feed_event(&e, closed_payload, sizeof(closed_payload), 6, t);
    EXPECT_EQ_U(evlog.count, 2);
    if (z) {
        EXPECT(!z->open);
    }
}

static void test_backlog_zone_change_of_state_not_applied(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    ats_model_put_zone_config(&model, 3, "Kitchen", 0x02, 0x0004, true);

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    feed_time_response(&e, 0xC90C, 0x6DBD, t); /* t0 = 2026-08-12 13:45:58 */

    /* Same "over a minute before t0" trick as test_backlog_event_not_applied_but_still_acked. */
    uint8_t old_payload[12];
    memcpy(old_payload, kZoneOpenFixture, sizeof(old_payload));
    uint16_t old_time_raw = (uint16_t)((13u << 11) | (44u << 5) | (0u));
    old_payload[2] = (uint8_t)(old_time_raw & 0xFF);
    old_payload[3] = (uint8_t)(old_time_raw >> 8);

    feed_event(&e, old_payload, sizeof(old_payload), 9, t);
    EXPECT_EQ_U(evlog.count, 1);
    EXPECT(!evlog.last.is_live);
    ats_model_zone_t *z = ats_model_find_zone(&model, 3);
    EXPECT(z != NULL);
    if (z) {
        /* Untouched -- a backlog burst from a print-unseals zone must never
         * mutate live state, same rule as area-armed/zone-alarm. This is
         * exactly the case the comment below calls out: a busy
         * zone's stored history must not replay into current state. */
        EXPECT(!z->open);
    }
}

static void test_live_zone_change_of_state_unknown_zone_is_noop(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    /* No zones configured at all. */

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    feed_time_response(&e, 0xC90C, 0x6DBD, t);

    feed_event(&e, kZoneOpenFixture, sizeof(kZoneOpenFixture), 5, t);
    EXPECT_EQ_U(evlog.count, 1);
    EXPECT(evlog.last.is_live);
    EXPECT_EQ_U(model.zone_count, 0); /* apply_event_to_model must never fabricate a zone */
}

/* --- 0x06/0x07 zone bypass -- closes the loop on a
 * bypass action (main.c's on_control_result() doc comment: the panel's own
 * live event is the only completion signal, for both an MQTT-triggered
 * bypass and one done at the keypad; this was previously never wired up at
 * all, so neither path ever showed up in HA). --- */

static void test_live_zone_bypass_updates_model(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    ats_model_put_zone_config(&model, 4, "Utility", 0x0E, 0x0001, false);

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    feed_time_response(&e, 0xC90C, 0x6DBD, t);

    feed_event(&e, kZoneBypassFixture, sizeof(kZoneBypassFixture), 5, t);
    EXPECT_EQ_U(evlog.count, 1);
    EXPECT(evlog.last.is_live);
    EXPECT_EQ_U(evlog.last.code, 0x06);

    ats_model_zone_t *z = ats_model_find_zone(&model, 4);
    EXPECT(z != NULL);
    if (z) {
        EXPECT(z->bypassed); /* 0x06 = zone-inhibited = bypassed */
    }

    /* 0x07 (zone-uninhibited) right after must clear it back. */
    uint8_t unbypass_payload[12];
    memcpy(unbypass_payload, kZoneBypassFixture, sizeof(unbypass_payload));
    unbypass_payload[4] = 0x07;
    feed_event(&e, unbypass_payload, sizeof(unbypass_payload), 6, t);
    EXPECT_EQ_U(evlog.count, 2);
    if (z) {
        EXPECT(!z->bypassed);
    }
}

static void test_backlog_zone_bypass_not_applied(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    ats_model_put_zone_config(&model, 4, "Utility", 0x0E, 0x0001, false);

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    feed_time_response(&e, 0xC90C, 0x6DBD, t); /* t0 = 2026-08-12 13:45:58 */

    uint8_t old_payload[12];
    memcpy(old_payload, kZoneBypassFixture, sizeof(old_payload));
    uint16_t old_time_raw = (uint16_t)((13u << 11) | (44u << 5) | (0u));
    old_payload[2] = (uint8_t)(old_time_raw & 0xFF);
    old_payload[3] = (uint8_t)(old_time_raw >> 8);

    feed_event(&e, old_payload, sizeof(old_payload), 9, t);
    EXPECT_EQ_U(evlog.count, 1);
    EXPECT(!evlog.last.is_live);
    ats_model_zone_t *z = ats_model_find_zone(&model, 4);
    EXPECT(z != NULL);
    if (z) {
        EXPECT(!z->bypassed); /* untouched -- backlog must never mutate the model */
    }
}

static void test_live_zone_bypass_unknown_zone_is_noop(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    /* No zones configured at all. */

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    feed_time_response(&e, 0xC90C, 0x6DBD, t);

    feed_event(&e, kZoneBypassFixture, sizeof(kZoneBypassFixture), 5, t);
    EXPECT_EQ_U(evlog.count, 1);
    EXPECT(evlog.last.is_live);
    EXPECT_EQ_U(model.zone_count, 0); /* apply_event_to_model must never fabricate a zone */
}

static void test_batch_complete_before_any_ack_still_clears_backlog(void)
{
    /* An empty backlog: the panel may send 0x45 unprompted, with no event
     * (and therefore no ACK) ever having gone out. */
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&e, &cmd, &model, &log, NULL, NULL);

    EXPECT(e.backlog_active);
    feed_batch_complete(&e, 0);
    EXPECT(!e.backlog_active);
}

/* --- alarm-latch backlog reconciliation (the alarm-latch design) ---
 * The one exception to "backlog never mutates the model": 0x00/0x02
 * carry the only information that can correct a seeded latch, so they're
 * applied here (via apply_backlog_to_model()) even though they're backlog.
 * Everything else must still be a strict no-op, which the last test below
 * checks explicitly. */

static void test_backlog_zone_alarm_clears_seeded_latch(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    ats_model_put_zone_config(&model, 3, "Kitchen", 0x02, 0x0004, true);
    ats_model_seed_zone_alarm(&model, 3, true, 0); /* as if restored from NVS/rediscovery */

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    feed_time_response(&e, 0xC90C, 0x6DBD, t);

    uint8_t old_payload[12];
    make_old_payload(kZoneAlarmRestoredFixture, old_payload);
    feed_event(&e, old_payload, sizeof(old_payload), 9, t);
    EXPECT(!evlog.last.is_live);

    ats_model_zone_t *z = ats_model_find_zone(&model, 3);
    EXPECT(z != NULL);
    if (z) {
        EXPECT(!z->alarm); /* backlog 0x02 clears the seeded latch */
    }
}

static void test_backlog_zone_alarm_sets_latch(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    ats_model_put_zone_config(&model, 3, "Kitchen", 0x02, 0x0004, true);

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    feed_time_response(&e, 0xC90C, 0x6DBD, t);

    uint8_t old_payload[12];
    make_old_payload(kZoneAlarmFixture, old_payload);
    feed_event(&e, old_payload, sizeof(old_payload), 9, t);
    EXPECT(!evlog.last.is_live);

    ats_model_zone_t *z = ats_model_find_zone(&model, 3);
    EXPECT(z != NULL);
    if (z) {
        /* Honouring only clears would under-report (F3) -- a backlog 0x00
         * with no seed at all must still latch. */
        EXPECT(z->alarm);
    }
}

static void test_backlog_zone_alarm_arrival_order_set_then_clear(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    ats_model_put_zone_config(&model, 3, "Kitchen", 0x02, 0x0004, true);

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    feed_time_response(&e, 0xC90C, 0x6DBD, t);

    uint8_t alarm_payload[12], restore_payload[12];
    make_old_payload(kZoneAlarmFixture, alarm_payload);
    make_old_payload(kZoneAlarmRestoredFixture, restore_payload);

    feed_event(&e, alarm_payload, sizeof(alarm_payload), 9, t);
    feed_event(&e, restore_payload, sizeof(restore_payload), 10, t);

    ats_model_zone_t *z = ats_model_find_zone(&model, 3);
    EXPECT(z != NULL);
    if (z) {
        EXPECT(!z->alarm); /* 0x00 then 0x02, arrival order, last one wins -- ends clear */
    }
}

static void test_backlog_zone_alarm_arrival_order_clear_then_set(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    ats_model_put_zone_config(&model, 3, "Kitchen", 0x02, 0x0004, true);
    ats_model_seed_zone_alarm(&model, 3, true, 0);

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    feed_time_response(&e, 0xC90C, 0x6DBD, t);

    uint8_t restore_payload[12], alarm_payload[12];
    make_old_payload(kZoneAlarmRestoredFixture, restore_payload);
    make_old_payload(kZoneAlarmFixture, alarm_payload);

    feed_event(&e, restore_payload, sizeof(restore_payload), 9, t);
    feed_event(&e, alarm_payload, sizeof(alarm_payload), 10, t);

    ats_model_zone_t *z = ats_model_find_zone(&model, 3);
    EXPECT(z != NULL);
    if (z) {
        EXPECT(z->alarm); /* 0x02 then 0x00, arrival order, last one wins -- ends set */
    }
}

static void test_backlog_other_codes_still_never_mutate(void)
{
    ats_panel_events_t e;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    event_log_t evlog = { 0 };
    setup(&e, &cmd, &model, &log, capture_event, &evlog);
    ats_model_put_zone_config(&model, 3, "Kitchen", 0x02, 0x0004, true);
    ats_model_put_area_config(&model, 2, "Verdieping");

    int64_t t = 0;
    t = run_until_send(&e, &log, t, 50, 2000);
    feed_time_response(&e, 0xC90C, 0x6DBD, t);

    /* The guard must still hold for everything except 0x00/0x02:
     * 0x96 (change-of-state), 0x0B (area-armed) and 0x06 (bypass). */
    uint8_t open_payload[12], bypass_payload[12], armed_payload[12];
    make_old_payload(kZoneOpenFixture, open_payload);
    make_old_payload(kZoneBypassFixture, bypass_payload);
    make_old_payload(kAreaArmedFixture, armed_payload);

    feed_event(&e, open_payload, sizeof(open_payload), 9, t);
    feed_event(&e, armed_payload, sizeof(armed_payload), 10, t);
    feed_event(&e, bypass_payload, sizeof(bypass_payload), 11, t);

    ats_model_zone_t *z = ats_model_find_zone(&model, 3);
    ats_model_area_t *a = ats_model_find_area(&model, 2);
    EXPECT(z != NULL);
    EXPECT(a != NULL);
    if (z) {
        EXPECT(!z->open);
        EXPECT(!z->bypassed);
    }
    if (a) {
        EXPECT(!a->armed);
    }
}

/* The panel does not use 0x0C for every disarm. Caught on the ATS2001
 * 2026-08-27: disarming during an alarm emits 0x4D, which the model ignored,
 * so the area stayed `armed` after the one disarm that matters most. Driven
 * through the real frame path, cloning kAreaArmedFixture and changing only
 * DATA1, so the DATA4-is-the-area assumption is exercised rather than
 * assumed. */
static void test_alternate_area_arm_disarm_codes(void)
{
    static const struct { uint8_t code; bool armed_after; } cases[] = {
        { 0x4D, false },  /* disarmed after/during alarm -- measured live */
        { 0x4F, false },  /* disarmed automatically by timezone */
        { 0xD8, false },  /* disarmed whilst in exit time */
        { 0x4E, true  },  /* armed automatically by timezone */
        { 0xD7, true  },  /* armed whilst in exit time */
    };

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ats_panel_events_t e;
        ats_panel_cmd_t cmd;
        ats_panel_model_t model;
        send_log_t log;
        event_log_t evlog = { 0 };
        setup(&e, &cmd, &model, &log, capture_event, &evlog);
        ats_model_put_area_config(&model, 2, "Verdieping");
        /* Start from the opposite state, so a code that is still ignored
         * fails this test instead of passing by coincidence. */
        ats_model_set_area_armed(&model, 2, !cases[i].armed_after, 500);

        int64_t t = 0;
        t = run_until_send(&e, &log, t, 50, 2000);
        feed_time_response(&e, 0xC90C, 0x6DBD, t);

        uint8_t payload[12];
        memcpy(payload, kAreaArmedFixture, sizeof(payload));
        payload[4] = cases[i].code;   /* DATA1 only; DATA4 stays area 2 */
        feed_event(&e, payload, sizeof(payload), 7, t);

        ats_model_area_t *a = ats_model_find_area(&model, 2);
        EXPECT(a != NULL);
        if (a) {
            EXPECT(a->armed == cases[i].armed_after);
        }
    }
}

/* The live tamper path, measured on the ATS2001 2026-08-27: sabotage emitted
 * 0x01 and a poll held during the fault read 0x21. Before this, a zone's
 * tamper field was poll-only with no live route at all. */
static void test_zone_fault_events_drive_tamper(void)
{
    static const struct { uint8_t code; bool tamper_after; } cases[] = {
        { 0x01, true  },   /* zone-in-fault */
        { 0x03, false },   /* zone-fault-restored */
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ats_panel_events_t e;
        ats_panel_cmd_t cmd;
        ats_panel_model_t model;
        send_log_t log;
        event_log_t evlog = { 0 };
        setup(&e, &cmd, &model, &log, capture_event, &evlog);
        ats_model_put_zone_config(&model, 3, "Deur", 0x0D, 0x0001, false);
        ats_model_set_zone_tamper(&model, 3, !cases[i].tamper_after, 500);

        int64_t t = 0;
        t = run_until_send(&e, &log, t, 50, 2000);
        feed_time_response(&e, 0xC90C, 0x6DBD, t);

        uint8_t payload[12];
        memcpy(payload, kZoneOpenFixture, sizeof(payload));  /* DATA2 = zone 3 */
        payload[4] = cases[i].code;
        feed_event(&e, payload, sizeof(payload), 7, t);

        ats_model_zone_t *z = ats_model_find_zone(&model, 3);
        EXPECT(z != NULL);
        if (z) {
            EXPECT(z->tamper == cases[i].tamper_after);
        }
    }
}

/* The poll stays authoritative over it: a fault that turns out not to be a
 * tamper must be corrected by the next status read, not latched forever. */
static void test_poll_clears_a_tamper_set_by_an_event(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_zone_config(&m, 3, "Deur", 0x0D, 0x0001, false);
    ats_model_set_zone_tamper(&m, 3, true, 1000);
    EXPECT(ats_model_find_zone(&m, 3)->tamper);

    ats_model_apply_zone_status(&m, 3, 0x63, 2000);
    EXPECT(!ats_model_find_zone(&m, 3)->tamper);
}

int main(void)
{
    test_decode_plain_data1();
    test_decode_escaped_data1();
    test_time_fetch_then_live_event_updates_model();
    test_time_fetch_gives_up_after_3_attempts();
    test_backlog_event_not_applied_but_still_acked();
    test_batch_complete_ends_backlog();
    test_live_zone_change_of_state_updates_model();
    test_backlog_zone_change_of_state_not_applied();
    test_live_zone_change_of_state_unknown_zone_is_noop();
    test_live_zone_bypass_updates_model();
    test_backlog_zone_bypass_not_applied();
    test_live_zone_bypass_unknown_zone_is_noop();
    test_next_event_ends_the_ack_wait();
    test_batch_complete_before_any_ack_still_clears_backlog();
    test_backlog_zone_alarm_clears_seeded_latch();
    test_backlog_zone_alarm_sets_latch();
    test_backlog_zone_alarm_arrival_order_set_then_clear();
    test_backlog_zone_alarm_arrival_order_clear_then_set();
    test_backlog_other_codes_still_never_mutate();
    test_alternate_area_arm_disarm_codes();
    test_zone_fault_events_drive_tamper();
    test_poll_clears_a_tamper_set_by_an_event();
    return test_summary("test_panel_events");
}
