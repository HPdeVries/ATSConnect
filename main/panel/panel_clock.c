#include "panel_clock.h"

#include <string.h>

/* Same generous per-request timeout and 3-attempt retry as every other
 * write/read in this codebase (panel_poll.c, panel_events.c). */
#define ATS_CLOCK_REQ_TIMEOUT_MS   5000
#define ATS_CLOCK_MAX_ATTEMPTS     3

/* Same pacing rationale as every other module's *_SETTLE_MS. */
#define ATS_CLOCK_SETTLE_MS 200

/* "Resync daily". Applied after every completed
 * attempt, success or final failure alike: a missed sync just means the
 * panel drifts a bit longer, not a reason to hammer retries. */
#define ATS_CLOCK_RESYNC_MS (24LL * 60 * 60 * 1000)

static void arm_send(ats_panel_clock_t *c, int64_t now_ms)
{
    c->pending_send = true;
    c->pending_until_ms = now_ms + ATS_CLOCK_SETTLE_MS;
}

static void finish_sync(ats_panel_clock_t *c, bool ok, int64_t now_ms)
{
    c->due_ms = now_ms + ATS_CLOCK_RESYNC_MS;
    if (c->on_result) {
        c->on_result(c->on_result_ctx, ok, &c->pending_write, c->skew_known, c->skew_seconds);
    }
}

static void start_write_phase(ats_panel_clock_t *c, int64_t now_ms)
{
    c->phase = ATS_CLOCK_PHASE_WRITE;
    c->req_attempt = 0;
    arm_send(c, now_ms);
}

static void send_read(ats_panel_clock_t *c, int64_t now_ms)
{
    uint8_t payload[1] = { 0x18 }; /* Mode A single-register read */
    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(c->cmd_type, 0, 0x25, payload, sizeof(payload), buf, sizeof(buf));
    if (c->transport.write) {
        c->transport.write(c->transport.ctx, buf, n);
    }
    ats_panel_cmd_claim(c->cmd, 0, now_ms, ATS_CLOCK_REQ_TIMEOUT_MS);
    c->awaiting_response = true;
}

static void send_write(ats_panel_clock_t *c, int64_t now_ms)
{
    uint16_t date_raw, time_raw;
    ats_datetime_encode(&c->pending_write, &date_raw, &time_raw);

    uint8_t payload[4];
    payload[0] = (uint8_t)(date_raw & 0xFF);
    payload[1] = (uint8_t)(date_raw >> 8);
    payload[2] = (uint8_t)(time_raw & 0xFF);
    payload[3] = (uint8_t)(time_raw >> 8);

    uint8_t buf[ATS_MAX_FRAME_LEN];
    /* SEQ pinned to 0 -- confirmed 2026-08-13 the real panel requires this
     * on every RS232 request (panel_session.c's next_seq()). */
    size_t n = ats_frame_build_long(c->cmd_type, 0, 0x18, payload, sizeof(payload), buf, sizeof(buf));
    if (c->transport.write) {
        c->transport.write(c->transport.ctx, buf, n);
    }
    ats_panel_cmd_claim(c->cmd, 0, now_ms, ATS_CLOCK_REQ_TIMEOUT_MS);
    c->awaiting_response = true;
}

void ats_panel_clock_init(ats_panel_clock_t *c, uint8_t cmd_type,
                           const ats_panel_transport_t *transport, ats_panel_cmd_t *cmd,
                           bool enabled, ats_panel_clock_now_cb_t now_cb, void *now_cb_ctx,
                           ats_panel_clock_cb_t on_result, void *on_result_ctx)
{
    memset(c, 0, sizeof(*c));
    c->cmd_type = cmd_type;
    c->transport = *transport;
    c->cmd = cmd;
    c->enabled = enabled;
    c->now_cb = now_cb;
    c->now_cb_ctx = now_cb_ctx;
    c->on_result = on_result;
    c->on_result_ctx = on_result_ctx;
    c->due_ms = 0; /* due immediately once wall-clock time is known */
}

void ats_panel_clock_on_frame(ats_panel_clock_t *c, const ats_frame_t *frame, int64_t now_ms)
{
    if (!c->awaiting_response) {
        return;
    }
    if (!ats_panel_cmd_matches(c->cmd, frame->seq)) {
        return;
    }

    if (c->phase == ATS_CLOCK_PHASE_READ && frame->is_long && frame->cmd == 0x18) {
        if (frame->len >= 4) {
            uint16_t date_raw = (uint16_t)(frame->payload[0] | ((uint16_t)frame->payload[1] << 8));
            uint16_t time_raw = (uint16_t)(frame->payload[2] | ((uint16_t)frame->payload[3] << 8));
            ats_datetime_t panel_old;
            ats_datetime_decode(date_raw, time_raw, &panel_old);
            /* Positive = the panel's own clock was running fast (ahead of
             * the trusted wall-clock value about to be written); negative
             * = running slow. */
            c->skew_seconds = (int32_t)(ats_datetime_to_seconds(&panel_old) -
                                         ats_datetime_to_seconds(&c->pending_write));
            c->skew_known = true;
        }
        ats_panel_cmd_release(c->cmd);
        c->awaiting_response = false;
        start_write_phase(c, now_ms);
        return;
    }

    if (c->phase == ATS_CLOCK_PHASE_WRITE && !frame->is_long && frame->type == ATS_TYPE_ACK) {
        ats_panel_cmd_release(c->cmd);
        c->awaiting_response = false;
        c->req_attempt = 0;
        finish_sync(c, true, now_ms);
        return;
    }
    /* Not our answer -- ignore without disturbing the claim,
 * same discipline as every other panel/ module. */
}

void ats_panel_clock_on_timeout(ats_panel_clock_t *c, int64_t now_ms)
{
    c->awaiting_response = false;
    c->req_attempt++;
    if (c->req_attempt < ATS_CLOCK_MAX_ATTEMPTS) {
        arm_send(c, now_ms); /* retry the same phase with the SAME latched value */
        return;
    }

    if (c->phase == ATS_CLOCK_PHASE_READ) {
        /* The read never answered -- skew stays unknown, but the write
         * (the actual point of a sync) still goes ahead. */
        c->skew_known = false;
        start_write_phase(c, now_ms);
        return;
    }

    c->req_attempt = 0;
    finish_sync(c, false, now_ms);
}

void ats_panel_clock_tick(ats_panel_clock_t *c, int64_t now_ms)
{
    if (!c->enabled) {
        return;
    }

    if (c->pending_send) {
        if (now_ms < c->pending_until_ms) {
            return;
        }
        c->pending_send = false;
        if (c->phase == ATS_CLOCK_PHASE_READ) {
            send_read(c, now_ms);
        } else {
            send_write(c, now_ms);
        }
        return;
    }

    if (c->awaiting_response) {
        return; /* on_frame()/on_timeout() drive what's next */
    }

    if (ats_panel_cmd_is_busy(c->cmd)) {
        return; /* something else (events, poll, keepalive) owns the slot */
    }

    if (now_ms < c->due_ms) {
        return;
    }

    ats_datetime_t dt;
    if (!c->now_cb || !c->now_cb(c->now_cb_ctx, &dt)) {
        return; /* no trusted time yet -- try again next tick, don't advance due_ms */
    }
    dt.flag = true; /* always write 1, never clear it */
    c->pending_write = dt;
    c->phase = ATS_CLOCK_PHASE_READ;
    c->skew_known = false;
    c->skew_seconds = 0;
    c->req_attempt = 0;
    arm_send(c, now_ms);
}
