#include "panel_poll.h"

#include <stdint.h>
#include <string.h>

/* Keeps a zone-range reply comfortably under the panel's confirmed ~122
 * byte cap (reply = 2 + one byte per zone requested).
 * 64 zones -> 66 bytes, the value the design notes itself confirms
 * working on the ATS4001 (highest zone 200) -- and the same span the HA
 * integration (`ZONE_POLL_CHUNK`) and `ats_monitor.py` already use.
 *
 * This module previously used 100 (102 bytes), an untested extrapolation
 * between "64 confirmed working" and "200 confirmed to fail" that was never
 * itself confirmed. Real hardware, 2026-08-17: on an installation with a
 * zone numbered 200, BOTH resulting 100-count chunks (1-100 and 101-200)
 * drew no reply at all, repeatedly -- 102 bytes fits under the ~122-byte
 * cap on paper but not in practice. Reverted to the one span the spec
 * actually confirms. */
#define ATS_POLL_ZONE_CHUNK_SPAN 64

/* Same generous per-request timeout as every other table/status read in
 * this codebase, and the same 3-attempt retry -- but on final failure,
 * poll skips the one chunk/area and moves on (the design's own "an unanswered
 * request does NOT always poison the session" -- the model just keeps
 * that zone/area's last-known value, not "unknown" forever). */
#define ATS_POLL_REQ_TIMEOUT_MS   5000
#define ATS_POLL_REQ_MAX_ATTEMPTS 3

/* Same pacing rationale as every other module's *_SETTLE_MS. */
#define ATS_POLL_SETTLE_MS 200

static void arm_send(ats_panel_poll_t *p, int64_t now_ms)
{
    p->pending_send = true;
    p->pending_until_ms = now_ms + ATS_POLL_SETTLE_MS;
}

static void zone_cycle_complete(ats_panel_poll_t *p, int64_t now_ms)
{
    p->activity = ATS_POLL_ACT_NONE;
    p->zone_due_ms = (p->zone_interval_s == 0)
                         ? INT64_MAX
                         : now_ms + (int64_t)p->zone_interval_s * 1000;
}

/* Any area not in a resting state. */
static bool any_area_unsettled(const ats_panel_poll_t *p)
{
    for (unsigned i = 0; i < p->model->area_count; i++) {
        if (!p->model->areas[i].enabled) {
            continue; /* an area that is not in use is never followed */
        }
        if (!ats_model_area_is_settled(&p->model->areas[i])) {
            return true;
        }
    }
    return false;
}

/* Arm (or re-arm) the follow poll if anything is unsettled. Called after
 * every area result and after an arm event reaches the model, so an exit
 * delay inherited on reconnect is picked up by the same path as a witnessed
 * one. Never shortens an already-armed schedule. */
static void follow_reconsider(ats_panel_poll_t *p, int64_t now_ms)
{
    if (!any_area_unsettled(p)) {
        p->follow_due_ms = INT64_MAX;
        p->follow_abandoned = false; /* rearm for the next unsettled period */
        return;
    }
    if (p->follow_abandoned || p->follow_due_ms != INT64_MAX) {
        return; /* gave up on this period, or already following */
    }
    p->follow_started_ms = now_ms;
    p->follow_polls = 0;
    p->follow_due_ms = now_ms; /* due immediately -- the design's optimistic 0x0B */
}

static void follow_cycle_complete(ats_panel_poll_t *p, int64_t now_ms)
{
    p->activity = ATS_POLL_ACT_NONE;
    p->follow_polls++;
    if (!any_area_unsettled(p)) {
        p->follow_due_ms = INT64_MAX; /* settled -- this is the normal exit */
        p->follow_abandoned = false;  /* rearm for the next unsettled period */
        return;
    }
    if (p->follow_abandoned) {
        /* ats_panel_poll_follow_stop() landed while this request was in
         * flight. It deliberately does not abort the request (that would
         * leave the shared queue claimed), so the latch has to be honoured
         * HERE as well -- otherwise the in-flight cycle's completion quietly
         * reschedules and undoes the stop. */
        p->follow_due_ms = INT64_MAX;
        return;
    }
    if (now_ms - p->follow_started_ms >= ATS_POLL_FOLLOW_MAX_MS) {
        /* Give up rather than poll a live panel forever. The model
         * keeps whatever it last read, which is visible in HA and on /status
         * -- a stuck `arming` is a better outcome than a permanent 5 s poll. */
        p->follow_due_ms = INT64_MAX;
        p->follow_abandoned = true;
        return;
    }
    p->follow_due_ms = now_ms + (p->follow_polls < ATS_POLL_FOLLOW_FAST_COUNT
                                     ? ATS_POLL_FOLLOW_FAST_MS
                                     : ATS_POLL_FOLLOW_SLOW_MS);
}

static void area_cycle_complete(ats_panel_poll_t *p, int64_t now_ms)
{
    if (p->area_cycle_is_follow) {
        follow_cycle_complete(p, now_ms);
        return;
    }
    p->activity = ATS_POLL_ACT_NONE;
    p->area_due_ms = (p->area_interval_s == 0)
                          ? INT64_MAX
                          : now_ms + (int64_t)p->area_interval_s * 1000;
    /* A full sweep is also an observation of every area, so it can both start
     * and end a follow poll -- this is the path that picks up an exit delay
     * the bridge never saw begin. */
    follow_reconsider(p, now_ms);
}

static void output_cycle_complete(ats_panel_poll_t *p, int64_t now_ms)
{
    p->activity = ATS_POLL_ACT_NONE;
    p->output_due_ms = (p->output_interval_s == 0)
                            ? INT64_MAX
                            : now_ms + (int64_t)p->output_interval_s * 1000;
}

static void start_zone_cycle(ats_panel_poll_t *p, int64_t now_ms)
{
    uint16_t lo, hi;
    if (!ats_model_zone_number_range(p->model, &lo, &hi)) {
        zone_cycle_complete(p, now_ms); /* nothing discovered yet -- nothing to seed */
        return;
    }
    p->activity = ATS_POLL_ACT_ZONES;
    p->zone_chunk_start = lo;
    p->zone_range_end = hi;
    p->req_attempt = 0;
    arm_send(p, now_ms);
}

/* Next index at or after `from` whose area is in use, or area_count
 * if there is none. Disabled areas are skipped by the sweep entirely rather
 * than queried and discarded -- the whole point is the link time: sixteen
 * areas took 7.5 s on the ATS2001, two take about one. */
static unsigned next_enabled_area(const ats_panel_poll_t *p, unsigned from)
{
    while (from < p->model->area_count && !p->model->areas[from].enabled) {
        from++;
    }
    return from;
}

static void start_area_cycle(ats_panel_poll_t *p, int64_t now_ms)
{
    p->area_cycle_is_follow = false;
    unsigned first = next_enabled_area(p, 0);
    if (first >= p->model->area_count) {
        /* No areas, or none in use. Completing is right: the cycle's job is
         * done, and the reschedule below keeps the interval honest. */
        area_cycle_complete(p, now_ms);
        return;
    }
    p->activity = ATS_POLL_ACT_AREAS;
    p->area_cycle_index = first;
    p->area_cycle_stop_index = p->model->area_count - 1;
    p->req_attempt = 0;
    arm_send(p, now_ms);
}

static void start_output_cycle(ats_panel_poll_t *p, int64_t now_ms)
{
    if (p->model->output_count == 0) {
        output_cycle_complete(p, now_ms); /* nothing configured -- nothing to poll */
        return;
    }
    p->activity = ATS_POLL_ACT_OUTPUTS;
    p->output_cycle_index = 0;
    p->output_cycle_stop_index = p->model->output_count - 1;
    p->req_attempt = 0;
    arm_send(p, now_ms);
}

/* One request for the FIRST unsettled area only -- the design's "must not touch
 * zones and must not touch settled areas". If several are unsettled at once
 * (two areas armed together) each successive follow poll picks up whichever
 * is still unsettled, so they drain in turn rather than needing a sweep. */
static void start_follow_cycle(ats_panel_poll_t *p, int64_t now_ms)
{
    for (unsigned i = 0; i < p->model->area_count; i++) {
        if (!p->model->areas[i].enabled) {
            continue;
        }
        if (!ats_model_area_is_settled(&p->model->areas[i])) {
            p->activity = ATS_POLL_ACT_AREAS;
            p->area_cycle_is_follow = true;
            p->area_cycle_index = i;
            p->area_cycle_stop_index = i;
            p->req_attempt = 0;
            arm_send(p, now_ms);
            return;
        }
    }
    p->follow_due_ms = INT64_MAX; /* nothing unsettled after all */
}

static void advance_zone_chunk(ats_panel_poll_t *p, int64_t now_ms)
{
    if (p->zone_chunk_end >= p->zone_range_end) {
        zone_cycle_complete(p, now_ms);
        return;
    }
    p->zone_chunk_start = (uint16_t)(p->zone_chunk_end + 1);
    arm_send(p, now_ms);
}

static void advance_area(ats_panel_poll_t *p, int64_t now_ms)
{
    if (p->area_cycle_index >= p->area_cycle_stop_index) {
        area_cycle_complete(p, now_ms);
        return;
    }
    unsigned next = next_enabled_area(p, p->area_cycle_index + 1);
    if (next > p->area_cycle_stop_index || next >= p->model->area_count) {
        area_cycle_complete(p, now_ms);
        return;
    }
    p->area_cycle_index = next;
    arm_send(p, now_ms);
}

static void advance_output(ats_panel_poll_t *p, int64_t now_ms)
{
    if (p->output_cycle_index >= p->output_cycle_stop_index) {
        output_cycle_complete(p, now_ms);
        return;
    }
    p->output_cycle_index++;
    arm_send(p, now_ms);
}

static void send_zone_chunk(ats_panel_poll_t *p, int64_t now_ms)
{
    unsigned end = (unsigned)p->zone_chunk_start + ATS_POLL_ZONE_CHUNK_SPAN - 1;
    if (end > 0xFFFFu) {
        end = 0xFFFFu;
    }
    if (end > p->zone_range_end) {
        end = p->zone_range_end;
    }
    p->zone_chunk_end = (uint16_t)end;

    uint8_t payload[4];
    payload[0] = (uint8_t)(p->zone_chunk_start & 0xFF);
    payload[1] = (uint8_t)(p->zone_chunk_start >> 8);
    payload[2] = (uint8_t)(p->zone_chunk_end & 0xFF);
    payload[3] = (uint8_t)(p->zone_chunk_end >> 8);

    uint8_t buf[ATS_MAX_FRAME_LEN];
    /* SEQ pinned to 0 -- confirmed 2026-08-13 the real panel requires this
     * on every RS232 request (panel_session.c's next_seq()). */
    size_t n = ats_frame_build_long(p->cmd_type, 0, 0x09, payload, sizeof(payload), buf, sizeof(buf));
    if (p->transport.write) {
        p->transport.write(p->transport.ctx, buf, n);
    }
    ats_panel_cmd_claim(p->cmd, 0, now_ms, ATS_POLL_REQ_TIMEOUT_MS);
    p->awaiting_response = true;
}

static void send_area_request(ats_panel_poll_t *p, int64_t now_ms)
{
    uint8_t area = p->model->areas[p->area_cycle_index].number;
    /* Area number sent twice -- the design's confirmed shape;
     * whether it's really `(starting, ending)` is an untested hypothesis
     * this module doesn't rely on. */
    uint8_t payload[2] = { area, area };

    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(p->cmd_type, 0, 0x60, payload, sizeof(payload), buf, sizeof(buf));
    if (p->transport.write) {
        p->transport.write(p->transport.ctx, buf, n);
    }
    ats_panel_cmd_claim(p->cmd, 0, now_ms, ATS_POLL_REQ_TIMEOUT_MS);
    p->awaiting_response = true;
}

static void send_output_request(ats_panel_poll_t *p, int64_t now_ms)
{
    uint8_t out = p->model->outputs[p->output_cycle_index].number;
    /* [OUT_LO OUT_HI OUT_LO OUT_HI] -- starting/ending
     * output, a single-output query has start == end (the design's own worked
     * example, and the 2026-09-02 trace analysis's output 17/32 examples). */
    uint8_t payload[4] = { out, 0, out, 0 };

    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(p->cmd_type, 0, 0x66, payload, sizeof(payload), buf, sizeof(buf));
    if (p->transport.write) {
        p->transport.write(p->transport.ctx, buf, n);
    }
    ats_panel_cmd_claim(p->cmd, 0, now_ms, ATS_POLL_REQ_TIMEOUT_MS);
    p->awaiting_response = true;
}

void ats_panel_poll_init(ats_panel_poll_t *p, uint8_t cmd_type,
                          const ats_panel_transport_t *transport,
                          ats_panel_cmd_t *cmd, ats_panel_model_t *model,
                          uint16_t zone_interval_s, uint16_t area_interval_s,
                          uint16_t output_interval_s,
                          ats_panel_poll_cb_t on_result, void *on_result_ctx)
{
    memset(p, 0, sizeof(*p));
    p->cmd_type = cmd_type;
    p->transport = *transport;
    p->cmd = cmd;
    p->model = model;
    p->on_result = on_result;
    p->on_result_ctx = on_result_ctx;
    p->zone_interval_s = zone_interval_s;
    p->area_interval_s = area_interval_s;
    p->output_interval_s = output_interval_s;
    p->zone_due_ms = 0; /* due immediately -- the startup seed */
    p->area_due_ms = 0;
    p->output_due_ms = 0;
    /* Not following yet. The startup seed sweep is itself an observation of
     * every area, so if this session is connecting in the middle of an exit
     * delay its completion is what starts the follow poll -- the
     * case an event-triggered design cannot see. */
    p->follow_due_ms = INT64_MAX;
    p->follow_started_ms = 0;
    p->follow_polls = 0;
    p->follow_abandoned = false;
    p->area_cycle_is_follow = false;
    p->area_cycle_stop_index = 0;
    p->activity = ATS_POLL_ACT_NONE;
}

void ats_panel_poll_on_frame(ats_panel_poll_t *p, const ats_frame_t *frame, int64_t now_ms)
{
    if (!p->awaiting_response) {
        return;
    }
    if (!ats_panel_cmd_matches(p->cmd, frame->seq)) {
        return;
    }

    if (p->activity == ATS_POLL_ACT_ZONES && frame->is_long && frame->cmd == 0x0A) {
        if (frame->len >= 2) {
            uint16_t start = (uint16_t)(frame->payload[0] | ((uint16_t)frame->payload[1] << 8));
            unsigned n = (unsigned)(frame->len - 2);
            for (unsigned i = 0; i < n; i++) {
                uint16_t zone = (uint16_t)(start + i);
                uint8_t status_byte = frame->payload[2 + i];
                if (ats_model_apply_zone_status(p->model, zone, status_byte, now_ms) && p->on_result) {
                    p->on_result(p->on_result_ctx, ATS_POLL_KIND_ZONE, zone, status_byte);
                }
            }
        }
        ats_panel_cmd_release(p->cmd);
        p->awaiting_response = false;
        p->req_attempt = 0;
        advance_zone_chunk(p, now_ms);
        return;
    }

    if (p->activity == ATS_POLL_ACT_AREAS && frame->is_long && frame->cmd == 0x61) {
        if (frame->len >= 2) {
            uint8_t area = frame->payload[0];
            uint8_t status_byte = frame->payload[1];
            if (ats_model_apply_area_status(p->model, area, status_byte, now_ms) && p->on_result) {
                p->on_result(p->on_result_ctx, ATS_POLL_KIND_AREA, area, status_byte);
            }
        }
        ats_panel_cmd_release(p->cmd);
        p->awaiting_response = false;
        p->req_attempt = 0;
        advance_area(p, now_ms);
        return;
    }

    if (p->activity == ATS_POLL_ACT_OUTPUTS && frame->is_long && frame->cmd == 0x67) {
        if (frame->len >= 3) {
            uint8_t output = frame->payload[0];
            uint8_t status_byte = frame->payload[2]; /* payload[1] is RESERVED */
            if (ats_model_apply_output_status(p->model, output, status_byte, now_ms) && p->on_result) {
                p->on_result(p->on_result_ctx, ATS_POLL_KIND_OUTPUT, output, status_byte);
            }
        }
        ats_panel_cmd_release(p->cmd);
        p->awaiting_response = false;
        p->req_attempt = 0;
        advance_output(p, now_ms);
        return;
    }

    /* Not this cycle's answer -- ignore without disturbing the claim,
 * same discipline as every other panel/ module. */
}

void ats_panel_poll_on_timeout(ats_panel_poll_t *p, int64_t now_ms)
{
    p->awaiting_response = false;
    p->req_attempt++;
    if (p->req_attempt < ATS_POLL_REQ_MAX_ATTEMPTS) {
        arm_send(p, now_ms); /* retry the same chunk/area */
        return;
    }
    p->req_attempt = 0;
    if (p->activity == ATS_POLL_ACT_ZONES) {
        advance_zone_chunk(p, now_ms);
    } else if (p->activity == ATS_POLL_ACT_AREAS) {
        advance_area(p, now_ms);
    } else if (p->activity == ATS_POLL_ACT_OUTPUTS) {
        advance_output(p, now_ms);
    }
}

void ats_panel_poll_tick(ats_panel_poll_t *p, int64_t now_ms)
{
    if (p->pending_send) {
        if (now_ms < p->pending_until_ms) {
            return;
        }
        p->pending_send = false;
        if (p->activity == ATS_POLL_ACT_ZONES) {
            send_zone_chunk(p, now_ms);
        } else if (p->activity == ATS_POLL_ACT_AREAS) {
            send_area_request(p, now_ms);
        } else if (p->activity == ATS_POLL_ACT_OUTPUTS) {
            send_output_request(p, now_ms);
        }
        return;
    }

    if (p->awaiting_response || p->activity != ATS_POLL_ACT_NONE) {
        return; /* mid-cycle -- on_frame()/on_timeout() drive what's next */
    }

    if (ats_panel_cmd_is_busy(p->cmd)) {
        return; /* something else (events, keepalive) owns the slot right now */
    }

    /* State-driven, so it is re-evaluated every tick rather than hooked off
     * the arm event: whatever put an area into an unsettled state -- a live
     * 0x0B, a seed sweep on a reconnect mid-exit-delay -- is picked up by the
     * same path. Bounded by area_count, at most 16. */
    follow_reconsider(p, now_ms);

    /* Follow first: it is one request, it is time-sensitive, and the periodic
     * schedules are off by default anyway. It cannot starve them -- a follow
     * poll completes in one request and then waits at least FAST_MS. */
    if (now_ms >= p->follow_due_ms) {
        start_follow_cycle(p, now_ms);
        return;
    }
    if (now_ms >= p->zone_due_ms) {
        start_zone_cycle(p, now_ms);
        return;
    }
    if (now_ms >= p->area_due_ms) {
        start_area_cycle(p, now_ms);
        return;
    }
    if (now_ms >= p->output_due_ms) {
        start_output_cycle(p, now_ms);
        return;
    }
}

void ats_panel_poll_follow_stop(ats_panel_poll_t *p)
{
    /* Deliberately does NOT touch `activity` -- a request already in flight
     * owns the shared queue and aborting it here would leave that claim
     * dangling. The cycle finishes normally; `follow_abandoned` is what stops
     * it rescheduling, and stops tick()'s state-driven re-arm too. */
    p->follow_due_ms = INT64_MAX;
    p->follow_abandoned = true;
}
