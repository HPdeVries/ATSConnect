#include "panel_control.h"

#if CONFIG_ATS_ENABLE_CONTROL

#include <string.h>

/* Same generous per-request timeout and 3-attempt retry as every other
 * write in this codebase (panel_clock.c, panel_poll.c). */
#define ATS_CONTROL_REQ_TIMEOUT_MS 5000
#define ATS_CONTROL_MAX_ATTEMPTS   3

/* Same pacing rationale as every other module's *_SETTLE_MS. */
#define ATS_CONTROL_SETTLE_MS 200

static void arm_send(ats_panel_control_t *c, int64_t now_ms)
{
    c->pending_send = true;
    c->pending_until_ms = now_ms + ATS_CONTROL_SETTLE_MS;
}

static void finish_current(ats_panel_control_t *c, bool ok)
{
    ats_control_request_t req = c->current;
    c->has_current = false;
    c->req_attempt = 0;
    if (c->on_result) {
        c->on_result(c->on_result_ctx, req.action, req.target, ok, req.user_idx);
    }
}

static void send_current(ats_panel_control_t *c, int64_t now_ms)
{
    uint8_t payload[3];
    uint8_t len;
    uint8_t cmd;

    /* (arm/disarm) / the design notes (bypass): those four share
     * CMD 0x02, distinguished by the first payload byte. Output SET/RESET
     *  is a DIFFERENT command family, CMD 0x03, payload [CC, OUT] --
     * do not fold it into the CMD 0x02 dispatch above it. SEQ pinned to 0 --
     * confirmed 2026-08-13 the real panel requires this on every RS232
     * request (panel_session.c's own next_seq()). */
    switch (c->current.action) {
    case ATS_CONTROL_ARM:
        cmd = 0x02;
        payload[0] = 0x09;
        payload[1] = (uint8_t)c->current.target;
        len = 2;
        break;
    case ATS_CONTROL_DISARM:
        cmd = 0x02;
        payload[0] = 0x05;
        payload[1] = (uint8_t)c->current.target;
        len = 2;
        break;
    case ATS_CONTROL_BYPASS:
        cmd = 0x02;
        payload[0] = 0x03;
        payload[1] = (uint8_t)(c->current.target & 0xFF);
        payload[2] = (uint8_t)(c->current.target >> 8);
        len = 3;
        break;
    case ATS_CONTROL_UNBYPASS:
        cmd = 0x02;
        payload[0] = 0x04;
        payload[1] = (uint8_t)(c->current.target & 0xFF);
        payload[2] = (uint8_t)(c->current.target >> 8);
        len = 3;
        break;
    case ATS_CONTROL_OUTPUT_SET:
        cmd = 0x03;
        payload[0] = 0x02; /* CC = SET */
        payload[1] = (uint8_t)c->current.target;
        len = 2;
        break;
    case ATS_CONTROL_OUTPUT_RESET:
        cmd = 0x03;
        payload[0] = 0x01; /* CC = RESET */
        payload[1] = (uint8_t)c->current.target;
        len = 2;
        break;
    default:
        return; /* ATS_CONTROL_NONE -- can't happen, has_current guards this */
    }

    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(c->cmd_type, 0, cmd, payload, len, buf, sizeof(buf));
    if (c->transport.write) {
        c->transport.write(c->transport.ctx, buf, n);
    }
    ats_panel_cmd_claim(c->cmd, 0, now_ms, ATS_CONTROL_REQ_TIMEOUT_MS);
    c->awaiting_response = true;
}

void ats_panel_control_init(ats_panel_control_t *c, uint8_t cmd_type,
                             const ats_panel_transport_t *transport, ats_panel_cmd_t *cmd,
                             ats_panel_control_cb_t on_result, void *on_result_ctx)
{
    memset(c, 0, sizeof(*c));
    c->cmd_type = cmd_type;
    c->transport = *transport;
    c->cmd = cmd;
    c->on_result = on_result;
    c->on_result_ctx = on_result_ctx;
}

static bool enqueue(ats_panel_control_t *c, ats_control_action_t action, uint16_t target, int8_t user_idx)
{
    if (c->queue_count >= ATS_CONTROL_QUEUE_LEN) {
        return false;
    }
    unsigned slot = (c->queue_head + c->queue_count) % ATS_CONTROL_QUEUE_LEN;
    c->queue[slot].action = action;
    c->queue[slot].target = target;
    c->queue[slot].user_idx = user_idx;
    c->queue_count++;
    return true;
}

bool ats_panel_control_enqueue_arm(ats_panel_control_t *c, uint8_t area, int8_t user_idx)
{
    return enqueue(c, ATS_CONTROL_ARM, area, user_idx);
}

bool ats_panel_control_enqueue_disarm(ats_panel_control_t *c, uint8_t area, int8_t user_idx)
{
    return enqueue(c, ATS_CONTROL_DISARM, area, user_idx);
}

bool ats_panel_control_enqueue_bypass(ats_panel_control_t *c, uint16_t zone, int8_t user_idx)
{
    return enqueue(c, ATS_CONTROL_BYPASS, zone, user_idx);
}

bool ats_panel_control_enqueue_unbypass(ats_panel_control_t *c, uint16_t zone, int8_t user_idx)
{
    return enqueue(c, ATS_CONTROL_UNBYPASS, zone, user_idx);
}

bool ats_panel_control_enqueue_output_set(ats_panel_control_t *c, uint8_t output, int8_t user_idx)
{
    return enqueue(c, ATS_CONTROL_OUTPUT_SET, output, user_idx);
}

bool ats_panel_control_enqueue_output_reset(ats_panel_control_t *c, uint8_t output, int8_t user_idx)
{
    return enqueue(c, ATS_CONTROL_OUTPUT_RESET, output, user_idx);
}

void ats_panel_control_on_frame(ats_panel_control_t *c, const ats_frame_t *frame, int64_t now_ms)
{
    (void)now_ms;
    if (!c->awaiting_response) {
        return;
    }
    if (!ats_panel_cmd_matches(c->cmd, frame->seq)) {
        return;
    }
    if (frame->is_long) {
        return; /* not our answer -- both expected replies are short frames */
    }

    if (frame->type == ATS_TYPE_ACK) {
        ats_panel_cmd_release(c->cmd);
        c->awaiting_response = false;
        finish_current(c, true);
        return;
    }

    if (frame->type == ATS_TYPE_CMD_REJECTED) {
        /* An explicit, definitive "no": treat it as
         * immediate failure rather than waiting out the timeout, same
         * discipline panel_discovery already applies to TYPE 0x47. Every
         * shape this module sends is Titan-verified/documented,
 * so a live rejection here would be a real, worth-
         * logging surprise -- the caller's on_result(ok=false) is what
         * surfaces that, not a silent retry of a request the panel has
         * already definitively refused. */
        ats_panel_cmd_release(c->cmd);
        c->awaiting_response = false;
        finish_current(c, false);
        return;
    }
    /* Not our answer -- ignore without disturbing the claim,
 * same discipline as every other panel/ module. */
}

void ats_panel_control_tick(ats_panel_control_t *c, int64_t now_ms)
{
    if (c->pending_send) {
        if (now_ms < c->pending_until_ms) {
            return;
        }
        c->pending_send = false;
        send_current(c, now_ms);
        return;
    }

    if (c->awaiting_response) {
        return; /* on_frame()/on_timeout() drive what's next */
    }

    if (ats_panel_cmd_is_busy(c->cmd)) {
        return; /* something else (events, keepalive) owns the slot */
    }

    if (!c->has_current) {
        if (c->queue_count == 0) {
            return;
        }
        c->current = c->queue[c->queue_head];
        c->queue_head = (c->queue_head + 1) % ATS_CONTROL_QUEUE_LEN;
        c->queue_count--;
        c->has_current = true;
        c->req_attempt = 0;
    }

    arm_send(c, now_ms);
}

void ats_panel_control_on_timeout(ats_panel_control_t *c, int64_t now_ms)
{
    c->awaiting_response = false;
    c->req_attempt++;
    if (c->req_attempt < ATS_CONTROL_MAX_ATTEMPTS) {
        arm_send(c, now_ms); /* retry the SAME request */
        return;
    }
    finish_current(c, false); /* give up on this one, tick() moves to the next queued request */
}

#endif /* CONFIG_ATS_ENABLE_CONTROL */
