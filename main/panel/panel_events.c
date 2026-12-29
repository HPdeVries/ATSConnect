#include "panel_events.h"

#include <string.h>

#include "fault_vocab.h"

/* Same pacing rationale as panel_session.c's ATS_STEP_SETTLE_MS and
 * panel_discovery.c's ATS_DISC_SETTLE_MS: never transmit in the same
 * instant as whatever triggered it. */
#define ATS_EVENTS_SETTLE_MS 200

/* One-shot time read (CMD 0x25 Mode A, REG=0x18) -- same generous timeout
 * as every other table/register read in this codebase. */
#define ATS_EVENTS_TIME_TIMEOUT_MS   5000
#define ATS_EVENTS_TIME_MAX_ATTEMPTS 3

/* Bounded wait after sending an event ACK for whatever the panel sends
 * next (another event, or TYPE 0x45). Not a retry -- if nothing arrives,
 * the panel simply has nothing more to say right now; go back to idle.
 * The READY-state liveness watchdog (panel_session.c) is what actually
 * detects a truly dead link. */
#define ATS_EVENTS_ACK_TIMEOUT_MS 5000

void ats_panel_events_decode_frame(const ats_frame_t *frame, ats_decoded_event_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!frame->is_long || frame->cmd != 0x0F || frame->len < 5) {
        return;
    }

    uint16_t date_raw = (uint16_t)(frame->payload[0] | ((uint16_t)frame->payload[1] << 8));
    uint16_t time_raw = (uint16_t)(frame->payload[2] | ((uint16_t)frame->payload[3] << 8));
    ats_datetime_decode(date_raw, time_raw, &out->timestamp);

    uint8_t data1 = frame->payload[4];
    if (data1 == 0xFF && frame->len >= 6) {
        /* Escaped 2-byte code: real code is
         * 0xFF00 | DATA2, and the remaining parameters shift down by one
         * (DATA3 becomes params[0], etc). */
        out->code = (uint16_t)(0xFF00 | frame->payload[5]);
        unsigned avail = (frame->len > 6) ? (unsigned)(frame->len - 6) : 0;
        unsigned n = (avail < 6) ? avail : 6;
        memcpy(out->params, &frame->payload[6], n);
    } else {
        out->code = data1;
        unsigned avail = (frame->len > 5) ? (unsigned)(frame->len - 5) : 0;
        unsigned n = (avail < 7) ? avail : 7;
        memcpy(out->params, &frame->payload[5], n);
    }
}

/* Maps the handful of event codes this step knows how to turn into a
 * model mutation. Everything else is decoded,
 * named and logged via the on_event callback but doesn't touch the model
 * -- most of the 306-entry registry has no known DATAn field layout yet
 * ("DATA3, DATA6, DATA7, DATA8 are undecoded across all event
 * types"). Never called for backlog events. */
static void apply_event_to_model(ats_panel_model_t *model, const ats_decoded_event_t *ev, int64_t now_ms)
{
    switch (ev->code) {
    case 0x00: /* zone-in-alarm, DATA2 = zone */
        ats_model_set_zone_alarm(model, ev->params[0], true, now_ms);
        break;
    case 0x02: /* zone-alarm-restored, DATA2 = zone */
        ats_model_set_zone_alarm(model, ev->params[0], false, now_ms);
        break;
    case 0x0B: /* area-armed, DATA4 = area (params[2]: DATA2,DATA3,DATA4 -> params[0,1,2]) */
        ats_model_set_area_armed(model, ev->params[2], true, now_ms);
        break;
    case 0x0C: /* area-disarmed, DATA4 = area */
        ats_model_set_area_armed(model, ev->params[2], false, now_ms);
        break;
    /* The panel does NOT use 0x0B/0x0C for every arm and disarm. Five more
     * change-of-state:area-* codes exist, and until 2026-08-27 all five fell
     * through `default:` and left the model asserting a stale armed state.
     *
     * 0x4D is the one that was caught, and it is the worst of them to miss:
     * disarming *during an alarm* emits 0x4D, not 0x0C, so the single disarm
     * that happens in a real incident was the one the bridge ignored. Measured
     * live on the ATS2001 (`data = 00 00 01 01`, area 1 user 1) -- byte for
     * byte the same shape as 0x0C, which is why DATA4 is read the same way.
     *
     * The other four have NO captured sample; their field layout is inherited
     * from the family, not measured. That is a deliberate, bounded risk: a
     * wrong index lands on a byte that is almost always 0, and
     * ats_model_set_area_armed() no-ops on an unknown area number, so the
     * failure mode is "nothing happens" -- which is exactly where they were
     * already. the design notes carries them as unverified. */
    case 0x50: /* burglar-cancel -- a GENERIC alarm-cancel despite the name
                * (it fires on fire alarms too), DATA4 =
                * area. This is the event-driven way out of `triggered`: the
                * area's alarm flag is written by the POLL, and on a default
                * install the next poll is the next reconnect, so without this
                * one alarm would publish `triggered` for hours. */
        ats_model_set_area_alarm(model, ev->params[2], false, now_ms);
        break;
    case 0x4D: /* area-disarmed-after-during-alarm -- measured */
        /* By its own name this disarm ends an alarm, so it clears both. */
        ats_model_set_area_alarm(model, ev->params[2], false, now_ms);
        ats_model_set_area_armed(model, ev->params[2], false, now_ms);
        break;
    case 0x4F: /* area-disarmed-automatically-by-tz (schedule) -- layout inferred */
    case 0xD8: /* area-disarmed-whilst-in-exit-time -- layout inferred */
        ats_model_set_area_armed(model, ev->params[2], false, now_ms);
        break;
    case 0x4E: /* area-armed-automatically-by-tz (schedule) -- layout inferred */
    case 0xD7: /* area-armed-whilst-in-exit-time -- layout inferred */
        ats_model_set_area_armed(model, ev->params[2], true, now_ms);
        break;
    /* The live tamper path, open as a question from 2026-08-15 until it was
     * measured on the ATS2001 2026-08-27: sabotaging zone 1 emitted 0x01, and
     * a poll held during the fault read 0x21 -- the byte the design notes already decodes
     * as tamper. The vendor's name is "fault", which may cover more than a
     * tamper, so this leans on the poll being authoritative: 0x63 clears the
     * flag, and a fault that is not a tamper is corrected by the next status
     * read instead of latching. */
    case 0x01: /* zone-in-fault, DATA2 = zone */
        ats_model_set_zone_tamper(model, ev->params[0], true, now_ms);
        break;
    case 0x03: /* zone-fault-restored, DATA2 = zone */
        ats_model_set_zone_tamper(model, ev->params[0], false, now_ms);
        break;
    case 0x06: /* change-of-state:zone-inhibited (bypassed), DATA2 = zone */
        ats_model_set_zone_bypassed(model, ev->params[0], true, now_ms);
        break;
    case 0x07: /* change-of-state:zone-uninhibited (un-bypassed), DATA2 = zone */
        ats_model_set_zone_bypassed(model, ev->params[0], false, now_ms);
        break;
    case 0x96: /* change-of-state:zone-active (open), DATA2 = zone, print-unseals only */
        ats_model_set_zone_open(model, ev->params[0], true, now_ms);
        break;
    case 0x97: /* change-of-state:zone-normal (closed), DATA2 = zone */
        ats_model_set_zone_open(model, ev->params[0], false, now_ms);
        break;
    default:
        break;
    }

    /* Device faults (mains/battery/fuse/tamper/offline on a DGP/HLL
     * expander, the panel itself, or a RAS keypad) -- "Panel status" plan,
     * 2026-08-28. fault_vocab.c's curated table is the single source of
     * truth both this mutation AND main.c's on_event() republish decision
     * read (same "one list, not two" invariant kEventFieldMap already
     * enforces, the project's own that change postmortem). Deliberately outside the
     * switch above: a fault code and a zone/area code are disjoint sets, so
     * this is never reached for anything the switch already handled, and
     * keeping it separate means adding a fault family never has to touch
     * that switch at all. DATA4 = subject for every row in the table
     * (ev->params[2] in this decoder's DATA2-relative indexing). */
    ats_fault_family_t fault_family;
    bool fault_is_restore;
    if (ats_fault_vocab_lookup(ev->code, &fault_family, &fault_is_restore)) {
        ats_model_set_fault(model, fault_family, ev->params[2], !fault_is_restore, now_ms);
    }
}

/* Backlog events never mutate the model -- with ONE
 * exception. 0x00/0x02 carry the only information that can correct a seeded
 * alarm latch (the alarm-latch design), and the latch is the only
 * runtime field with no poll path to re-derive it from. Applied in arrival
 * order, last one wins: the backlog is a contiguous SUFFIX of history (the
 * panel replays stored-but-unacknowledged events, the design notes "The
 * event queue model, corrected"; order confirmed),
 * so replaying both directions converges on the panel's own current state,
 * and a wraparound that loses an old 0x00 simply leaves the seeded value in
 * place. Applying only 0x02 -- the conservative-looking option -- is the
 * UNSAFE one: honouring clears while ignoring sets can only ratchet toward
 * "clear", including from a stale record, which is an under-report.
 * Provenance-free via ats_model_seed_zone_alarm(): a replayed record is not
 * a live observation, so source/last_seen_ms/last_change_ms must not move. */
static bool apply_backlog_to_model(ats_panel_model_t *model, const ats_decoded_event_t *ev)
{
    switch (ev->code) {
    case 0x00: return ats_model_seed_zone_alarm(model, ev->params[0], true, 0);
    case 0x02: return ats_model_seed_zone_alarm(model, ev->params[0], false, 0);
    default:   return false; /* everything else stays out of the model */
    }
}

static void arm(ats_panel_events_t *e, ats_events_state_t next, int64_t now_ms)
{
    e->state = next;
    e->pending_send = true;
    e->pending_until_ms = now_ms + ATS_EVENTS_SETTLE_MS;
}

static void send_time_fetch(ats_panel_events_t *e, int64_t now_ms)
{
    uint8_t payload[1] = { 0x18 }; /* Mode A single-register read */
    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(e->cmd_type, 0, 0x25, payload, sizeof(payload), buf, sizeof(buf));
    if (e->transport.write) {
        e->transport.write(e->transport.ctx, buf, n);
    }
    ats_panel_cmd_claim(e->cmd, 0, now_ms, ATS_EVENTS_TIME_TIMEOUT_MS);
    e->state = ATS_EV_WAITING_TIME;
}

static void send_ack(ats_panel_events_t *e, int64_t now_ms)
{
    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_short(ATS_TYPE_EVENT_ACK, e->ack_owed_seq, buf, sizeof(buf));
    if (e->transport.write) {
        e->transport.write(e->transport.ctx, buf, n);
    }
    e->ack_owed = false;
    ats_panel_cmd_claim(e->cmd, e->ack_owed_seq, now_ms, ATS_EVENTS_ACK_TIMEOUT_MS);
    e->state = ATS_EV_WAITING_ACK;
}

void ats_panel_events_init(ats_panel_events_t *e, uint8_t cmd_type,
                            const ats_panel_transport_t *transport,
                            ats_panel_cmd_t *cmd, ats_panel_model_t *model,
                            ats_panel_events_cb_t on_event, void *on_event_ctx)
{
    memset(e, 0, sizeof(*e));
    e->cmd_type = cmd_type;
    e->transport = *transport;
    e->cmd = cmd;
    e->model = model;
    e->on_event = on_event;
    e->on_event_ctx = on_event_ctx;
    e->backlog_active = true;
    e->state = ATS_EV_IDLE;
}

void ats_panel_events_on_frame(ats_panel_events_t *e, const ats_frame_t *frame, int64_t now_ms)
{
    if (!frame->is_long) {
        if (frame->type == ATS_TYPE_BATCH_COMPLETE) {
            /* Marks the end of the BATCH, not of one event
             *  -- may arrive unprompted (e.g. an empty backlog) or as
             * what follows our last ACK; either way, backlog is over. */
            e->backlog_active = false;
            if (e->state == ATS_EV_WAITING_ACK && ats_panel_cmd_matches(e->cmd, frame->seq)) {
                ats_panel_cmd_release(e->cmd);
                e->state = ATS_EV_IDLE;
            }
        }
        return;
    }

    if (frame->cmd == 0x0F) {
        /* The panel sending the NEXT event ends the post-ACK wait just as
         * TYPE 0x45 does -- it is the other half of what
         * ATS_EVENTS_ACK_TIMEOUT_MS's own comment promises, and it was
         * missing: only the 0x45 branch below released the slot, so a
         * second event arriving during the wait sat there until the full
         * 5 s timeout expired before its own ACK could be armed.
         * Measured on real hardware 2026-08-14: two events 630 ms apart
         * were ACKed 410 ms and 5000 ms after arrival respectively. Costs
         * ~5 s per event through a reconnect backlog, stalling polling and
         * putting live alarms behind stored history. */
        if (e->state == ATS_EV_WAITING_ACK && ats_panel_cmd_matches(e->cmd, frame->seq)) {
            ats_panel_cmd_release(e->cmd);
            e->state = ATS_EV_IDLE;
        }

        ats_decoded_event_t ev;
        ats_panel_events_decode_frame(frame, &ev);

        int64_t event_seconds = ats_datetime_to_seconds(&ev.timestamp);
        ev.is_live = !e->backlog_active ||
                     (e->time_known && event_seconds >= e->t0_seconds - 60);

        if (ev.is_live) {
            apply_event_to_model(e->model, &ev, now_ms);
        } else {
            apply_backlog_to_model(e->model, &ev);
        }
        if (e->on_event) {
            e->on_event(e->on_event_ctx, &ev);
        }

        /* Per protocol, the panel doesn't send the next event until this
         * one is ACKed -- so ack_owed should never already be true here.
         * If it somehow is anyway, ACKing the newer one is the safer
         * failure mode (keeps the flow moving) over getting stuck. */
        e->ack_owed = true;
        e->ack_owed_seq = frame->seq;
        return;
    }

    if (frame->cmd == 0x18 && e->state == ATS_EV_WAITING_TIME && ats_panel_cmd_matches(e->cmd, frame->seq)) {
        if (frame->len >= 4) {
            uint16_t date_raw = (uint16_t)(frame->payload[0] | ((uint16_t)frame->payload[1] << 8));
            uint16_t time_raw = (uint16_t)(frame->payload[2] | ((uint16_t)frame->payload[3] << 8));
            ats_datetime_t dt;
            ats_datetime_decode(date_raw, time_raw, &dt);
            e->t0_seconds = ats_datetime_to_seconds(&dt);
            e->time_known = true;
        }
        ats_panel_cmd_release(e->cmd);
        e->state = ATS_EV_IDLE;
        return;
    }

    /* Anything else -- ignore without disturbing whatever's outstanding. */
}

void ats_panel_events_on_timeout(ats_panel_events_t *e, int64_t now_ms)
{
    (void)now_ms;
    if (e->state == ATS_EV_WAITING_TIME) {
        e->time_fetch_attempt++;
        if (e->time_fetch_attempt >= ATS_EVENTS_TIME_MAX_ATTEMPTS) {
            e->time_fetch_given_up = true;
        }
    }
    /* ATS_EV_WAITING_ACK times out into idle too -- see the macro's doc
     * comment above; not a failure, just "nothing more right now". */
    e->state = ATS_EV_IDLE;
}

void ats_panel_events_tick(ats_panel_events_t *e, int64_t now_ms)
{
    if (e->pending_send) {
        if (now_ms < e->pending_until_ms) {
            return;
        }
        e->pending_send = false;
        if (e->state == ATS_EV_PENDING_ACK) {
            send_ack(e, now_ms);
        } else if (e->state == ATS_EV_PENDING_FETCH) {
            send_time_fetch(e, now_ms);
        }
        return;
    }

    if (e->state != ATS_EV_IDLE) {
        return; /* waiting on the queue -- caller drives timeouts */
    }

    if (ats_panel_cmd_is_busy(e->cmd)) {
        return; /* something else (keepalive) currently owns the slot */
    }

    /* A queued ACK always takes priority over the one-shot time read --
     * keeps the event flow moving rather than stalling it behind a
     * register read that only matters for backlog classification. */
    if (e->ack_owed) {
        arm(e, ATS_EV_PENDING_ACK, now_ms);
    } else if (!e->time_known && !e->time_fetch_given_up) {
        arm(e, ATS_EV_PENDING_FETCH, now_ms);
    }
}
