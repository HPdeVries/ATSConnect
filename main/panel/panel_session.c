#include "panel_session.h"

#include <string.h>

/* Per-step handshake timeout and retry count. */
#define ATS_HANDSHAKE_TIMEOUT_MS   2000
#define ATS_HANDSHAKE_MAX_ATTEMPTS 3

/* General command-queue timeout, used by keepalive (and later
 * discovery/polling) once in READY: "5000ms,
 * generous against the ~300ms worst-case transmission". */
#define ATS_CMD_TIMEOUT_MS 5000

/* Beat every 10s of idleness. */
#define ATS_KEEPALIVE_IDLE_MS 10000

/* Declare the link down after 35s of total silence from the panel,
 * deliberately below the measured 45-60s fatal gap
 *  so the device notices before the panel would have dropped it. */
#define ATS_LIVENESS_TIMEOUT_MS 35000

/* Defensive pacing between every handshake step -- the design notes used
 * ~150ms and flagged it as untested at zero delay; bring-up against the
 * live ATS3001 on 2026-08-13 settled it: login ACKs fine with no pre-delay,
 * but a node-type request sent immediately after that ACK draws no reply at
 * all (three attempts, three timeouts). Applying this pacing before EVERY
 * step, not just wake-up -> login, fixed it. */
#define ATS_STEP_SETTLE_MS 200

/* Reconnect backoff. NOT the literal 1/2/5/10/30s of the design notes --
 * that schedule is overridden by the same section's harder rule, carried
 * from measurement: the panel needs >=20s between
 * sessions or it returns empty/partial tables. Every step here is clamped
 * to that floor, then settles at 30s.
 *
 * There is no clean session close to shorten this with: the panel's own
 * hangup-connection command takes the computer port down until a power
 * cycle. Never send it. */
static const int64_t kBackoffMs[] = { 20000, 20000, 30000, 30000, 30000 };
#define ATS_BACKOFF_STEPS (sizeof(kBackoffMs) / sizeof(kBackoffMs[0]))

static void set_state(ats_panel_session_t *s, ats_panel_state_t new_state, int64_t now_ms)
{
    ats_panel_state_t old = s->state;
    s->state = new_state;
    s->state_entered_ms = now_ms; /* the design's "time in state" -- stamped on every transition, not just READY */
    if (old != new_state && s->on_state_change) {
        s->on_state_change(s->state_cb_ctx, old, new_state);
    }
}

static uint8_t next_seq(ats_panel_session_t *s)
{
    /* CONFIRMED on real hardware, bring-up 2026-08-13: the live ATS3001
     * requires SEQ==0 on every RS232 request, not just login. Login with
     * SEQ=0 always ACKed; node-type sent with SEQ=1 (then 2, then 3 on
     * retry) drew zero reply, three times, over two separate test runs --
     * reverting to SEQ=0 for node-type fixed it immediately, and the
     * session then ran cleanly through VERSION, READY, a keepalive
     * round-trip and a live event. Every RS232 frame previously captured
     * in this project also happened to use SEQ=0 (the ATSREMOTE PoC
     * hardcoded it), but that had never been confirmed as a REQUIREMENT
     * until this was tested directly.
     *
     * This costs nothing: the link tolerates only one outstanding request
     * at a time, so SEQ was never
     * load-bearing for matching a reply to its request in this design --
     * panel_cmd's single-slot queue already guarantees there is at most one
     * possible match. Pinning to 0 is therefore not a workaround, it's the
     * correct permanent behaviour for this transport. */
    (void)s;
    return 0;
}

static void send_bytes(ats_panel_session_t *s, const uint8_t *buf, size_t len, int64_t now_ms)
{
    if (len == 0) {
        return;
    }
    if (s->transport.write) {
        s->transport.write(s->transport.ctx, buf, len);
    }
    /* Any transmission resets the idle keepalive clock 
     * ("any successful request resets the keepalive timer") --
     * resetting on send rather than on ack is the safe direction, since
     * the hard rule to respect is "never go 45s without SENDING
     * something". */
    s->last_tx_ms = now_ms;
}

/* Arms a deferred send: `action` fires from tick() once ATS_STEP_SETTLE_MS
 * has passed, rather than being sent in the same instant as whatever
 * triggered it. */
static void defer_send(ats_panel_session_t *s, ats_pending_send_t action, int64_t now_ms)
{
    s->pending_send = action;
    s->pending_until_ms = now_ms + ATS_STEP_SETTLE_MS;
}

static void send_wakeup(ats_panel_session_t *s, int64_t now_ms)
{
    uint8_t buf[8];
    size_t n = ats_frame_build_wakeup(buf, sizeof(buf), 5);
    send_bytes(s, buf, n, now_ms);
    s->attempt = 0;
    set_state(s, ATS_PANEL_WAKEUP, now_ms);
    defer_send(s, ATS_PENDING_SEND_LOGIN, now_ms);
}

static void send_login(ats_panel_session_t *s, int64_t now_ms)
{
    uint8_t payload[6];
    payload[0] = s->cfg.addr;
    memcpy(&payload[1], s->password_bcd, 5);

    uint8_t seq = next_seq(s);
    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(s->cmd_type, seq, 0x01, payload, sizeof(payload), buf, sizeof(buf));
    send_bytes(s, buf, n, now_ms);
    ats_panel_cmd_claim(&s->cmd, seq, now_ms, ATS_HANDSHAKE_TIMEOUT_MS);
    set_state(s, ATS_PANEL_LOGIN, now_ms);
}

static void send_ui_control(ats_panel_session_t *s, int64_t now_ms)
{
    /* Vendor IP-module runtime initialization. This is
     * a direct command write, not the Mode-A CMD 0x25 register read of the
     * same logical ui-control record. The write action itself enables push
     * delivery even when a later read already returns these three bytes. */
    static const uint8_t payload[3] = { 0x81, 0x00, 0xFE };
    uint8_t seq = next_seq(s);
    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(s->cmd_type, seq, 0x91, payload, sizeof(payload), buf, sizeof(buf));
    send_bytes(s, buf, n, now_ms);
    ats_panel_cmd_claim(&s->cmd, seq, now_ms, ATS_HANDSHAKE_TIMEOUT_MS);
    set_state(s, ATS_PANEL_UI_CONTROL, now_ms);
}

static void send_node_type(ats_panel_session_t *s, int64_t now_ms)
{
    uint8_t seq = next_seq(s);
    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(s->cmd_type, seq, 0x7A, NULL, 0, buf, sizeof(buf));
    send_bytes(s, buf, n, now_ms);
    ats_panel_cmd_claim(&s->cmd, seq, now_ms, ATS_HANDSHAKE_TIMEOUT_MS);
    s->node_type_acked = false;
    set_state(s, ATS_PANEL_NODE_TYPE, now_ms);
}

static void send_version(ats_panel_session_t *s, int64_t now_ms)
{
    uint8_t seq = next_seq(s);
    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(s->cmd_type, seq, 0x23, NULL, 0, buf, sizeof(buf));
    send_bytes(s, buf, n, now_ms);
    ats_panel_cmd_claim(&s->cmd, seq, now_ms, ATS_HANDSHAKE_TIMEOUT_MS);
    set_state(s, ATS_PANEL_VERSION, now_ms);
}

static void send_keepalive(ats_panel_session_t *s, int64_t now_ms)
{
    uint8_t seq = next_seq(s);
    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_short(ATS_TYPE_KEEPALIVE, seq, buf, sizeof(buf));
    send_bytes(s, buf, n, now_ms);
    ats_panel_cmd_claim(&s->cmd, seq, now_ms, ATS_CMD_TIMEOUT_MS);
}

static void enter_backoff(ats_panel_session_t *s, int64_t now_ms)
{
    ats_panel_cmd_release(&s->cmd);
    s->events_active = false;
    size_t idx = (s->backoff_index < ATS_BACKOFF_STEPS) ? s->backoff_index : ATS_BACKOFF_STEPS - 1;
    s->backoff_until_ms = now_ms + kBackoffMs[idx];
    if (s->backoff_index < ATS_BACKOFF_STEPS) {
        s->backoff_index++;
    }
    set_state(s, ATS_PANEL_BACKOFF, now_ms);
}


static void enter_ready(ats_panel_session_t *s, int64_t now_ms)
{
    /* Seed the freshly-discovered model from the latch -- Alarm Latch build
     * plan. A zone no longer in the table is simply not found here,
     * and is deliberately LEFT in the latch rather than pruned: absence may
     * be a partial table read (the project's "treat any zero count as
     * retryable"), and pruning on it would discard a real latched alarm.
     * `since_ms = 0` marks it seeded, not witnessed this session (model
     * field's own alarm_since_ms doc comment). Placed here, before
     * anything else in this function and well before set_state() below, is
     * what will make Stage 4's "READY implies the model is authoritative"
     * write gate true by construction. */
    for (unsigned i = 0; i < s->latch.count; i++) {
        ats_model_seed_zone_alarm(&s->model, s->latch.numbers[i], true, 0);
    }

    /* decide which areas are in use before anything reads
     * the area list. Placed here rather than in discovery because it depends
     * on the ZONE table being complete -- the derivation is "has at least one
     * zone assigned" -- and on the operator's overrides, which discovery has
     * no business knowing about. Before poll init below, so the seed sweep
     * already skips disabled areas. */
    ats_model_apply_area_enable(&s->model, s->area_force_on, s->area_force_off);

    /* Output list -- config-driven (this struct's own
     * output_list doc comment), so unlike zones/areas it has to be replayed
     * here rather than discovered. Before poll init below, same reasoning as
     * area_enable just above: the seed sweep needs the outputs present. */
    for (unsigned i = 0; i < s->output_list_count; i++) {
        ats_model_put_output_config(&s->model, s->output_list[i]);
    }

    ats_panel_cmd_release(&s->cmd);
    s->attempt = 0;
    s->backoff_index = 0;
    s->last_rx_ms = now_ms;
    s->last_tx_ms = now_ms;
    /* Events were initialized immediately after this session's UI_CONTROL
     * ACK, before node/version/discovery. Do NOT initialize them again here:
     * the first TYPE 0x45 may already have ended the startup backlog, and
     * resetting the gate would misclassify later live events as history. */
    /* Same reasoning for polling: fresh due-times means the startup seed
     *  re-runs after every reconnect too, not just the first
     * connect of the process's lifetime. */
    ats_panel_poll_init(&s->poll, s->cmd_type, &s->transport, &s->cmd, &s->model,
                         s->poll_zone_interval_s, s->poll_area_interval_s, s->poll_output_interval_s,
                         s->on_poll_result, s->on_poll_result_ctx);
    /* Same reasoning again: a fresh due_ms=0 means a reconnect retries the
     * sync soon rather than waiting out whatever was left of the previous
     * session's 24h timer -- harmless (an extra sync is idempotent) and
     * consistent with discovery's/poll's own "fresh state every READY
     * entry" precedent. */
    ats_panel_clock_init(&s->clock, s->cmd_type, &s->transport, &s->cmd,
                         s->clock_sync_enabled, s->clock_now_cb, s->clock_now_cb_ctx,
                         s->on_clock_result, s->on_clock_result_ctx);
    /* Same reasoning again: a fresh due_ms=0 means the boot/reconnect
     * diagnostics seed re-runs after every reconnect too, not just the
     * first connect of the process's lifetime. */
    ats_panel_diag_init(&s->diag, s->cmd_type, &s->transport, &s->cmd, &s->model,
                        s->on_diag_result, s->on_diag_result_ctx);
#if CONFIG_ATS_ENABLE_CONTROL
    /* Same reasoning again: a fresh (empty) queue on every READY entry is
     * deliberate, not an oversight -- see ats_panel_session_control_arm()'s
     * own doc comment on why a request from a prior disconnected period
     * isn't carried forward. */
    ats_panel_control_init(&s->control, s->cmd_type, &s->transport, &s->cmd,
                            s->on_control_result, s->on_control_result_ctx);
#endif
    /* "N reconnects since boot" -- the first-ever READY isn't
     * a reconnect, every one after it is. */
    if (s->session_established) {
        s->reconnect_count++;
    } else {
        s->session_established = true;
    }
    set_state(s, ATS_PANEL_READY, now_ms);
}

/* VERSION succeeded -- read the panel's own zones/areas/words/users
 *  before publishing anything.
 * Re-runs on every (re)connect, matching the design notes ("full rediscovery ...
 * on demand, and after every reconnect"): config may have changed while
 * disconnected, so a fresh model each session is correct, not wasteful. */
static void enter_discovery(ats_panel_session_t *s, int64_t now_ms)
{
    /* Carry the latch across the wipe below -- the alarm-latch design
     * D8/the design notes. The zone_count guard is the project's "treat any zero count as
     * retryable" applied here: a session that never populated a table (the
     * very first connect of this process's lifetime) must not overwrite
     * whatever ats_panel_session_set_latch() seeded before start() (Stage
     * 4's boot-time NVS read). */
    if (s->model.zone_count > 0) {
        ats_alarm_latch_from_model(&s->latch, &s->model);
    }
    ats_model_init(&s->model);
    ats_panel_discovery_init(&s->discovery, s->cmd_type, &s->transport, &s->cmd, &s->model);
    ats_panel_discovery_start(&s->discovery, now_ms);
    set_state(s, ATS_PANEL_DISCOVERY, now_ms);
}

bool ats_panel_session_init(ats_panel_session_t *s, const ats_panel_config_t *cfg,
                             const ats_panel_transport_t *transport,
                             ats_panel_state_cb_t on_state_change, void *state_cb_ctx)
{
    if (cfg->addr > 3) {
        return false;
    }
    memset(s, 0, sizeof(*s));
    s->cfg = *cfg;
    if (!ats_panel_encode_password(cfg->password, s->password_bcd)) {
        return false;
    }
    s->cmd_type = ats_frame_type_cmd(cfg->addr);
    s->resp_type = ats_frame_type_resp(cfg->addr);
    s->transport = *transport;
    ats_panel_cmd_init(&s->cmd);
    s->state = ATS_PANEL_IDLE;
    s->on_state_change = on_state_change;
    s->state_cb_ctx = state_cb_ctx;
    return true;
}

void ats_panel_session_start(ats_panel_session_t *s, int64_t now_ms)
{
    if (s->state != ATS_PANEL_IDLE) {
        return;
    }
    send_wakeup(s, now_ms);
}


void ats_panel_session_set_event_cb(ats_panel_session_t *s, ats_panel_events_cb_t cb, void *ctx)
{
    s->on_event = cb;
    s->on_event_ctx = ctx;
}

void ats_panel_session_set_poll_config(ats_panel_session_t *s, uint16_t zone_interval_s, uint16_t area_interval_s,
                                        uint16_t output_interval_s)
{
    s->poll_zone_interval_s = zone_interval_s;
    s->poll_area_interval_s = area_interval_s;
    s->poll_output_interval_s = output_interval_s;
}

void ats_panel_session_set_output_list(ats_panel_session_t *s, const uint8_t *list, uint8_t count)
{
    if (count > ATS_MODEL_MAX_OUTPUTS) {
        count = ATS_MODEL_MAX_OUTPUTS; /* defensive -- callers are expected to already respect this cap */
    }
    memcpy(s->output_list, list, count);
    s->output_list_count = count;
}

void ats_panel_session_set_poll_cb(ats_panel_session_t *s, ats_panel_poll_cb_t cb, void *ctx)
{
    s->on_poll_result = cb;
    s->on_poll_result_ctx = ctx;
}

void ats_panel_session_poll_now(ats_panel_session_t *s)
{
    s->poll.zone_due_ms = 0;
    s->poll.area_due_ms = 0;
    s->poll.output_due_ms = 0;
}

void ats_panel_session_set_area_enable(ats_panel_session_t *s, uint16_t force_on, uint16_t force_off)
{
    s->area_force_on = force_on;
    s->area_force_off = force_off;
}

void ats_panel_session_set_latch(ats_panel_session_t *s, const ats_alarm_latch_t *l)
{
    s->latch = *l;
}

void ats_panel_session_clear_latch(ats_panel_session_t *s)
{
    /* Every zone currently in the model, not just whatever's in s->latch --
     * the two should agree, but this is the operator's explicit "make it
     * agree" button (build plan D9), so it clears alarm state directly
     * rather than trusting the latch set is already in sync with it. */
    for (unsigned i = 0; i < s->model.zone_count; i++) {
        ats_model_seed_zone_alarm(&s->model, s->model.zones[i].number, false, 0);
    }
    ats_alarm_latch_clear(&s->latch);
}

void ats_panel_session_set_clock_config(ats_panel_session_t *s, bool enabled,
                                         ats_panel_clock_now_cb_t now_cb, void *now_cb_ctx,
                                         ats_panel_clock_cb_t on_result, void *on_result_ctx)
{
    s->clock_sync_enabled = enabled;
    s->clock_now_cb = now_cb;
    s->clock_now_cb_ctx = now_cb_ctx;
    s->on_clock_result = on_result;
    s->on_clock_result_ctx = on_result_ctx;
}

void ats_panel_session_clock_sync_now(ats_panel_session_t *s)
{
    s->clock.due_ms = 0;
}

void ats_panel_session_set_diag_cb(ats_panel_session_t *s, ats_panel_diag_cb_t cb, void *ctx)
{
    s->on_diag_result = cb;
    s->on_diag_result_ctx = ctx;
}

void ats_panel_session_diag_now(ats_panel_session_t *s)
{
    ats_panel_diag_trigger_now(&s->diag);
}

#if CONFIG_ATS_ENABLE_CONTROL
void ats_panel_session_set_control_cb(ats_panel_session_t *s, ats_panel_control_cb_t cb, void *ctx)
{
    s->on_control_result = cb;
    s->on_control_result_ctx = ctx;
}

bool ats_panel_session_control_arm(ats_panel_session_t *s, uint8_t area, int8_t user_idx)
{
    if (s->state != ATS_PANEL_READY) {
        return false;
    }
    return ats_panel_control_enqueue_arm(&s->control, area, user_idx);
}

bool ats_panel_session_control_disarm(ats_panel_session_t *s, uint8_t area, int8_t user_idx)
{
    if (s->state != ATS_PANEL_READY) {
        return false;
    }
    return ats_panel_control_enqueue_disarm(&s->control, area, user_idx);
}

bool ats_panel_session_control_bypass(ats_panel_session_t *s, uint16_t zone, int8_t user_idx)
{
    if (s->state != ATS_PANEL_READY) {
        return false;
    }
    return ats_panel_control_enqueue_bypass(&s->control, zone, user_idx);
}

bool ats_panel_session_control_unbypass(ats_panel_session_t *s, uint16_t zone, int8_t user_idx)
{
    if (s->state != ATS_PANEL_READY) {
        return false;
    }
    return ats_panel_control_enqueue_unbypass(&s->control, zone, user_idx);
}

bool ats_panel_session_control_output_set(ats_panel_session_t *s, uint8_t output, int8_t user_idx)
{
    if (s->state != ATS_PANEL_READY) {
        return false;
    }
    return ats_panel_control_enqueue_output_set(&s->control, output, user_idx);
}

bool ats_panel_session_control_output_reset(ats_panel_session_t *s, uint8_t output, int8_t user_idx)
{
    if (s->state != ATS_PANEL_READY) {
        return false;
    }
    return ats_panel_control_enqueue_output_reset(&s->control, output, user_idx);
}
#endif

void ats_panel_session_on_frame(ats_panel_session_t *s, const ats_frame_t *frame, int64_t now_ms)
{
    s->last_rx_ms = now_ms; /* liveness: last frame of ANY kind */

    /* UI_CONTROL may release the stored event queue before READY. Route the
     * event stream globally from its ACK onward instead of letting the
     * handshake/discovery state-specific handlers discard it. A CMD 0x18
     * reply is consumed here only when it belongs to events' one-shot t0
     * read; in READY the clock module uses the same reply shape. */
    if (s->events_active) {
        bool event_frame = frame->is_long && frame->cmd == 0x0F;
        bool batch_complete = !frame->is_long && frame->type == ATS_TYPE_BATCH_COMPLETE;
        bool event_time_reply = frame->is_long && frame->cmd == 0x18 &&
                                s->events.state == ATS_EV_WAITING_TIME &&
                                ats_panel_cmd_matches(&s->cmd, frame->seq);
        if (event_frame || batch_complete || event_time_reply) {
            ats_panel_events_on_frame(&s->events, frame, now_ms);
            return;
        }
    }

    switch (s->state) {
    case ATS_PANEL_LOGIN:
        if (!frame->is_long && frame->type == ATS_TYPE_ACK && ats_panel_cmd_matches(&s->cmd, frame->seq)) {
            ats_panel_cmd_release(&s->cmd);
            s->attempt = 0;
            defer_send(s, ATS_PENDING_SEND_UI_CONTROL, now_ms);
        }
        break;

    case ATS_PANEL_UI_CONTROL:
        if (!frame->is_long && frame->type == ATS_TYPE_ACK && ats_panel_cmd_matches(&s->cmd, frame->seq)) {
            ats_panel_cmd_release(&s->cmd);
            s->attempt = 0;
            /* Once per successful login/reconnect, and early enough to ACK
             * the management-connected event/backlog the write can release. */
            ats_panel_events_init(&s->events, s->cmd_type, &s->transport, &s->cmd, &s->model,
                                  s->on_event, s->on_event_ctx);
            s->events_active = true;
            defer_send(s, ATS_PENDING_SEND_NODE_TYPE, now_ms);
        }
        break;

    case ATS_PANEL_NODE_TYPE:
        if (!ats_panel_cmd_matches(&s->cmd, frame->seq)) {
            break;
        }
        if (!frame->is_long && frame->type == ATS_TYPE_ACK && !s->node_type_acked) {
            /* "The 0x7A step ACKs first and answers second".
 * Don't treat this ACK as the answer; give the
             * delayed response its own full timeout window. */
            s->node_type_acked = true;
            ats_panel_cmd_extend(&s->cmd, now_ms);
        } else if (frame->is_long && frame->cmd == 0x7A) {
            ats_panel_cmd_release(&s->cmd);
            s->attempt = 0;
            defer_send(s, ATS_PENDING_SEND_VERSION, now_ms);
        }
        break;

    case ATS_PANEL_VERSION:
        if (frame->is_long && frame->cmd == 0x24 && ats_panel_cmd_matches(&s->cmd, frame->seq)) {
            /* payload[0] is a node identifier, the
             * rest is the ASCII version string. */
            size_t n = (frame->len > 0) ? (size_t)(frame->len - 1) : 0;
            if (n > sizeof(s->version_str) - 1) {
                n = sizeof(s->version_str) - 1;
            }
            if (n > 0) {
                memcpy(s->version_str, &frame->payload[1], n);
            }
            s->version_str[n] = '\0';
            s->attempt = 0;
            enter_discovery(s, now_ms);
        }
        break;

    case ATS_PANEL_DISCOVERY:
        ats_panel_discovery_on_frame(&s->discovery, frame, now_ms);
        if (ats_panel_discovery_is_done(&s->discovery)) {
            enter_ready(s, now_ms);
        }
        break;

    case ATS_PANEL_READY:
        if (!frame->is_long &&
            (frame->type == ATS_TYPE_ACK || frame->type == ATS_TYPE_CMD_REJECTED) &&
            ats_panel_cmd_matches(&s->cmd, frame->seq)) {
            /* A plain ACK matches keepalive's own success reply, panel_clock's
             * CMD 0x18 write ACK, AND panel_control's arm/disarm/bypass ACK --
             * all three are the identical short-frame shape (unlike events/
             * poll, which never used a bare ACK as their success signal).
             * TYPE_CMD_REJECTED (0x43) is control-only 
             * (an explicit, definitive "no" to a control request; nothing else
             * in this codebase sends a shape the panel would ever reject).
             * The single-slot queue guarantees at most one of
             * {keepalive, clock, control} is ever actually outstanding at a
             * time (each only arms a send when nothing higher-priority owns
             * the slot -- see the tick() ordering below), so asking in
             * priority order is a correct disambiguation, not a guess. */
#if CONFIG_ATS_ENABLE_CONTROL
            if (ats_panel_control_is_waiting(&s->control)) {
                ats_panel_control_on_frame(&s->control, frame, now_ms);
            } else
#endif
            if (ats_panel_clock_is_waiting(&s->clock)) {
                ats_panel_clock_on_frame(&s->clock, frame, now_ms);
            } else {
                ats_panel_cmd_release(&s->cmd); /* keepalive ACKed */
            }
        } else {
            /* Everything else in READY -- events (CMD 0x0F), batch-complete
             * (TYPE 0x45), the events module's own time-read reply
             * (CMD 0x18), zone/area status replies (CMD 0x0A/0x61)
 * , panel_clock's own CMD 0x18 READ-phase
             * reply, and panel_diag's own CMD
             * 0x72/0x65/0x63 replies ("Panel status" plan) -- is events',
             * poll's, clock's or diag's concern. Trying all four
             * unconditionally is safe: each checks internally whether it
             * currently has an outstanding claim matching this frame's
             * shape before acting, and only one of the four can ever
             * actually be waiting at a time
             * (panel_session_tick() never lets more than one arm a send in
             * the same window -- see panel_poll.h's doc comment). The
             * `else` matters: a long frame can never satisfy the ACK branch
             * above (is_long is false there), so this can't mis-route a
             * keepalive reply.
             *
             * Bug fixed 2026-08-14: this branch originally omitted
             * ats_panel_clock_on_frame() entirely, so panel_clock's READ
             * phase reply (a long CMD 0x18 frame, indistinguishable in
             * shape from events' own t0 fetch) was silently dropped on
             * every sync -- the read always timed out (3 attempts, 5s
             * each) and fell back to skew_known=false, which is exactly why
             * the clock-skew MQTT sensor read "unknown" on every real sync
             * despite the write itself succeeding. panel_clock.c's own host
             * tests never caught this because they drive the module
             * directly, bypassing this dispatch entirely -- see
             * test_panel_session.c's new clock-enabled case, added
             * specifically to close that gap. */
            ats_panel_poll_on_frame(&s->poll, frame, now_ms);
            ats_panel_clock_on_frame(&s->clock, frame, now_ms);
            ats_panel_diag_on_frame(&s->diag, frame, now_ms);
#if CONFIG_ATS_ENABLE_CONTROL
            /* panel_control never expects a long-frame reply (both its
             * outcomes -- ACK, reject -- are short frames, handled above),
             * so this is defensive-only: harmless, since on_frame() itself
             * ignores anything that isn't its own expected shape. */
            ats_panel_control_on_frame(&s->control, frame, now_ms);
#endif
        }
        break;

    case ATS_PANEL_IDLE:
    case ATS_PANEL_WAKEUP:
    case ATS_PANEL_BACKOFF:
        break;
    }
}

void ats_panel_session_tick(ats_panel_session_t *s, int64_t now_ms)
{
    /* Before READY, events still have absolute priority after UI_CONTROL.
     * This both obtains the panel-clock t0 before discovery and lets an
     * activation/backlog event ACK delay the next handshake command rather
     * than the other way around. Route this module's timeout before the
     * handshake/discovery owner gets a chance to interpret it as its own. */
    if (s->events_active && s->state != ATS_PANEL_READY && s->state != ATS_PANEL_BACKOFF) {
        bool events_owned_slot = ats_panel_events_is_waiting(&s->events);
        if (events_owned_slot && ats_panel_cmd_check_timeout(&s->cmd, now_ms)) {
            ats_panel_events_on_timeout(&s->events, now_ms);
        }
        ats_panel_events_tick(&s->events, now_ms);
        if (ats_panel_events_owns_slot(&s->events)) {
            return;
        }
    }

    if (s->pending_send != ATS_PENDING_NONE && now_ms >= s->pending_until_ms) {
        ats_pending_send_t action = s->pending_send;
        s->pending_send = ATS_PENDING_NONE;
        switch (action) {
        case ATS_PENDING_SEND_LOGIN:      send_login(s, now_ms); break;
        case ATS_PENDING_SEND_UI_CONTROL: send_ui_control(s, now_ms); break;
        case ATS_PENDING_SEND_NODE_TYPE:  send_node_type(s, now_ms); break;
        case ATS_PENDING_SEND_VERSION:    send_version(s, now_ms); break;
        case ATS_PENDING_NONE:            break;
        }
        return;
    }

    switch (s->state) {
    case ATS_PANEL_IDLE:
    case ATS_PANEL_WAKEUP:
        break;

    case ATS_PANEL_LOGIN:
    case ATS_PANEL_UI_CONTROL:
    case ATS_PANEL_NODE_TYPE:
    case ATS_PANEL_VERSION:
        if (ats_panel_cmd_check_timeout(&s->cmd, now_ms)) {
            /* An unsolicited event can interleave with an already-sent
             * handshake request. Some panels will not finish that request
             * until the event is ACKed. Once its timeout frees the shared
             * slot, drain the event first and defer (rather than count) the
             * interrupted handshake retry; otherwise a perfectly live event
             * stream could consume all three attempts and force BACKOFF
             * without ever receiving its required 0x73. */
            if (s->events_active && s->events.ack_owed) {
                ats_pending_send_t retry = ATS_PENDING_SEND_VERSION;
                if (s->state == ATS_PANEL_LOGIN) {
                    retry = ATS_PENDING_SEND_LOGIN;
                } else if (s->state == ATS_PANEL_UI_CONTROL) {
                    retry = ATS_PENDING_SEND_UI_CONTROL;
                } else if (s->state == ATS_PANEL_NODE_TYPE) {
                    retry = ATS_PENDING_SEND_NODE_TYPE;
                }
                defer_send(s, retry, now_ms);
                ats_panel_events_tick(&s->events, now_ms);
                break;
            }
            s->attempt++;
            if (s->attempt >= ATS_HANDSHAKE_MAX_ATTEMPTS) {
                enter_backoff(s, now_ms);
            } else if (s->state == ATS_PANEL_LOGIN) {
                send_login(s, now_ms);
            } else if (s->state == ATS_PANEL_UI_CONTROL) {
                send_ui_control(s, now_ms);
            } else if (s->state == ATS_PANEL_NODE_TYPE) {
                send_node_type(s, now_ms);
            } else {
                send_version(s, now_ms);
            }
        }
        break;

    case ATS_PANEL_DISCOVERY:
        /* Discovery has its own bounded retry/timeout structure (up to 3
         * phase attempts x 20s gap per table) and will
         * always eventually call itself done -- but if the link is simply
         * dead, that bound is minutes, not seconds. Apply the same 35s
         * liveness watchdog as READY so a dead link is
         * caught quickly instead of grinding through every phase first. */
        if (now_ms - s->last_rx_ms >= ATS_LIVENESS_TIMEOUT_MS) {
            enter_backoff(s, now_ms);
            break;
        }
        ats_panel_discovery_tick(&s->discovery, now_ms);
        if (ats_panel_discovery_is_done(&s->discovery)) {
            enter_ready(s, now_ms);
        }
        break;

    case ATS_PANEL_READY: {
        /* The shared queue has up to six possible owners in READY --
         * keepalive (below), panel_events, panel_control 
         * (when compiled in), panel_poll, panel_clock, and panel_diag
         * ("Panel status" plan).
         * ats_panel_cmd_check_timeout() only tells us "something timed
         * out", not whose it was, so ask every module BEFORE releasing the
         * slot and route the timeout to whichever actually owned it -- see
         * each module's own header doc comment. At most one can ever be
         * "waiting" simultaneously (same reasoning as the tick ordering
         * below), so this if/else-if is exhaustive, not a priority guess. */
        bool events_owned_slot = ats_panel_events_is_waiting(&s->events);
#if CONFIG_ATS_ENABLE_CONTROL
        bool control_owned_slot = ats_panel_control_is_waiting(&s->control);
#endif
        bool poll_owned_slot = ats_panel_poll_is_waiting(&s->poll);
        bool clock_owned_slot = ats_panel_clock_is_waiting(&s->clock);
        bool diag_owned_slot = ats_panel_diag_is_waiting(&s->diag);
        if (ats_panel_cmd_check_timeout(&s->cmd, now_ms)) {
            if (events_owned_slot) {
                ats_panel_events_on_timeout(&s->events, now_ms);
#if CONFIG_ATS_ENABLE_CONTROL
            } else if (control_owned_slot) {
                ats_panel_control_on_timeout(&s->control, now_ms);
#endif
            } else if (poll_owned_slot) {
                ats_panel_poll_on_timeout(&s->poll, now_ms);
            } else if (clock_owned_slot) {
                ats_panel_clock_on_timeout(&s->clock, now_ms);
            } else if (diag_owned_slot) {
                ats_panel_diag_on_timeout(&s->diag, now_ms);
            }
            /* else: a missed keepalive ACK alone does not mean the link is
             * down -- the liveness check below is the authoritative
             * disconnect signal. Freeing the slot
             * here just lets the next idle mark try again. */
        }
        if (now_ms - s->last_rx_ms >= ATS_LIVENESS_TIMEOUT_MS) {
            enter_backoff(s, now_ms);
            break;
        }
        /* Events always ticks first and unconditionally -- promptly ACKing
         * an incoming push matters more than anything else sharing this
         * queue (the design's own lesson: an unacked event wedges
         * the whole link). Control ticks next, once events is idle: a
         * user-initiated arm/disarm/bypass is more time-sensitive than
         * periodic status polling but must never preempt an event ACK.
         * Poll ticks once events+control are idle; clock (once/day) only
         * once all three are idle; diag (read-only diagnostics, lowest
         * priority besides keepalive) only once all four are idle. This
         * one-directional
         * priority chain is what actually prevents any two modules from
         * arming a send in the same "armed but not yet claimed" window
         * that ats_panel_cmd_is_busy() alone can't see -- see
         * panel_poll.h's doc comment for the full reasoning. Do not
         * "simplify" this to ticking everything unconditionally. */
        ats_panel_events_tick(&s->events, now_ms);
        bool events_busy_now = ats_panel_events_owns_slot(&s->events);
#if CONFIG_ATS_ENABLE_CONTROL
        if (!events_busy_now) {
            ats_panel_control_tick(&s->control, now_ms);
        }
        bool control_busy_now = ats_panel_control_owns_slot(&s->control);
#else
        bool control_busy_now = false;
#endif
        if (!events_busy_now && !control_busy_now) {
            ats_panel_poll_tick(&s->poll, now_ms);
        }
        bool poll_busy_now = ats_panel_poll_owns_slot(&s->poll);
        if (!events_busy_now && !control_busy_now && !poll_busy_now) {
            ats_panel_clock_tick(&s->clock, now_ms);
        }
        bool clock_busy_now = ats_panel_clock_owns_slot(&s->clock);
        /* Diagnostics (supply/EOL/DGP/RAS presence, "Panel status" plan) --
         * lowest priority besides keepalive itself. Read-only background
         * information must never delay an event ACK, a control send, a
         * poll, or the daily clock sync. */
        if (!events_busy_now && !control_busy_now && !poll_busy_now && !clock_busy_now) {
            ats_panel_diag_tick(&s->diag, now_ms);
        }
        bool diag_busy_now = ats_panel_diag_owns_slot(&s->diag);
        if (!events_busy_now && !control_busy_now && !poll_busy_now && !clock_busy_now &&
            !diag_busy_now &&
            !ats_panel_cmd_is_busy(&s->cmd) && (now_ms - s->last_tx_ms) >= ATS_KEEPALIVE_IDLE_MS) {
            send_keepalive(s, now_ms);
        }
        break;
    }

    case ATS_PANEL_BACKOFF:
        if (now_ms >= s->backoff_until_ms) {
            send_wakeup(s, now_ms);
        }
        break;
    }
}
