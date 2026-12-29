#pragma once

/* Panel session state machine (handshake)
 * (keepalive) (liveness/reconnect) (one outstanding request)
 *  (discovery): VERSION success hands off to an
 * embedded ats_panel_discovery_t, which drives its own request/response
 * cycle through the same single-slot command queue before the session ever
 * reaches READY.
 *
 * Portable C: depends only on link/ats_frame.h, panel_cmd.h and panel/
 * (discovery + model), not on ESP-IDF, so it can be driven by either the
 * real UART task (main/panel_task) or a host test against the mock panel.
 * The caller owns the clock (`now_ms`) and the transport; this module
 * never blocks and never sleeps.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "alarm_latch.h"
#include "ats_frame.h"
#include "ats_panel_transport.h"
#include "panel_clock.h"
#include "panel_cmd.h"
#include "panel_control.h"
#include "panel_diag.h"
#include "panel_discovery.h"
#include "panel_events.h"
#include "panel_model.h"
#include "panel_poll.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ATS_PANEL_IDLE = 0,
    ATS_PANEL_WAKEUP,
    ATS_PANEL_LOGIN,
    ATS_PANEL_UI_CONTROL,
    ATS_PANEL_NODE_TYPE,
    ATS_PANEL_VERSION,
    ATS_PANEL_DISCOVERY,
    ATS_PANEL_READY,
    ATS_PANEL_BACKOFF,
} ats_panel_state_t;

typedef struct {
    uint8_t addr;              /* 0-3, basic (RS232) framing */
    char    password[11];      /* 10 ASCII digits + NUL */
} ats_panel_config_t;

typedef void (*ats_panel_state_cb_t)(void *ctx, ats_panel_state_t old_state, ats_panel_state_t new_state);

typedef enum {
    ATS_PENDING_NONE = 0,
    ATS_PENDING_SEND_LOGIN,
    ATS_PENDING_SEND_UI_CONTROL,
    ATS_PENDING_SEND_NODE_TYPE,
    ATS_PENDING_SEND_VERSION,
} ats_pending_send_t;

typedef struct {
    ats_panel_config_t    cfg;
    uint8_t               password_bcd[5];
    uint8_t               cmd_type;   /* ats_frame_type_cmd(cfg.addr), cached */
    uint8_t               resp_type;  /* ats_frame_type_resp(cfg.addr), cached -- also what the caller's framer must be configured with */

    ats_panel_transport_t transport;
    ats_panel_cmd_t        cmd;        /* single-slot queue */

    ats_panel_state_t     state;
    uint8_t                next_seq;   /* unused for now -- confirmed 2026-08-13 the real panel requires SEQ==0 on RS232, see next_seq() in panel_session.c */
    unsigned               attempt;    /* per-step retry count, 0..2 (3 attempts) */
    bool                    node_type_acked;

    /* Deferred send, armed after each successful step so the next command
     * isn't transmitted in the same instant as the previous step's reply --
     * confirmed necessary on real hardware (bring-up 2026-08-13): the live
     * ATS3001 ACKs login instantly but never answers a node-type request
     * sent with zero delay after that ACK, the design's own
     * "~150ms ... hasn't been tested at zero delay" turned out to matter.
     * 0 = none pending. */
    ats_pending_send_t      pending_send;
    int64_t                 pending_until_ms;

    int64_t                last_rx_ms; /* liveness */
    int64_t                last_tx_ms; /* idle-triggered keepalive */

    unsigned                backoff_index;
    int64_t                 backoff_until_ms;

    /* "time in state" and "reconnects since boot" on the
     * status page's Connection block. state_entered_ms is stamped on every
     * transition (set_state()'s own job); reconnect_count increments each
     * time READY is entered again after the first time -- session_established
     * is what tells enter_ready() "again" from "for the first time". */
    int64_t                 state_entered_ms;
    unsigned                reconnect_count;
    bool                    session_established;

    char                    version_str[13]; /* filled once VERSION succeeds */

    /* Discovery and the model it fills in. Both
     * embedded here rather than owned by the caller: DISCOVERY is drawn as
     * a session state in the state diagram, and discovery needs the
     * same single-slot command queue (s->cmd) the handshake and keepalive
     * already share, so keeping it inside the session is what lets it
     * reuse `cmd` and `transport` directly instead of exposing them. */
    ats_panel_discovery_t   discovery;
    ats_panel_model_t       model;

    /* Zones believed latched-in-alarm, carried ACROSS enter_discovery()'s
     * model wipe (the alarm-latch design) -- .alarm is the only runtime
     * zone field with no other recovery path (open/tamper/bypassed are
     * re-established by the READY poll seed; nothing in the protocol
     * reports "this zone is latched"). Owned
     * exclusively by whichever task drives this session's tick/on_frame
     * calls (panel_task in the real firmware) -- same single-owner rule as
     * every other field here. Written in enter_discovery()'s snapshot and
     * by ats_panel_session_set_latch() (Stage 4's boot-time NVS seed);
     * read in enter_ready()'s seed loop. */
    ats_alarm_latch_t       latch;
    uint16_t                area_force_on;
    uint16_t                area_force_off;

    /* Output list (2026-09-02) -- config-driven, not
     * panel-discovered, so unlike zones/areas it can't be built by
     * panel_discovery.c. Set once at boot (ats_panel_session_set_output_list())
     * and replayed into the freshly-wiped model on every enter_ready(), same
     * "fresh state every READY entry" precedent as area_force_on/off above. */
    uint8_t                 output_list[ATS_MODEL_MAX_OUTPUTS];
    uint8_t                 output_list_count;

    /* Live events, initialized as soon as the
     * post-login UI_CONTROL write is ACKed. That command can immediately
     * release a stored event batch, so waiting until READY (after the much
     * longer discovery pass) would leave those events un-ACKed and can wedge
     * the link. The module keeps sharing `cmd`/`transport` in READY exactly
     * as before; during the remaining handshake/discovery it gets priority
     * only while it is fetching t0 or draining/ACKing an event batch. */
    ats_panel_events_t      events;
    bool                    events_active; /* true from UI_CONTROL ACK through this session */
    ats_panel_events_cb_t   on_event;
    void                    *on_event_ctx;

    /* Zone/area status polling -- also active
     * only in READY, third module sharing the queue. Ticked with LOWER
     * priority than events (panel_session.c's READY tick only calls
     * ats_panel_poll_tick() when ats_panel_events_owns_slot() is false) --
     * see panel_poll.h's own doc comment for why that ordering, not a
     * symmetric check on both sides, is what actually prevents both
     * modules from arming a send in the same window. */
    ats_panel_poll_t        poll;
    uint16_t                 poll_zone_interval_s; /* 0 = seed once only, the default */
    uint16_t                 poll_area_interval_s;
    uint16_t                 poll_output_interval_s;
    ats_panel_poll_cb_t      on_poll_result;
    void                     *on_poll_result_ctx;

    /* Daily clock sync -- also active only in
     * READY, LOWEST-priority of the four modules sharing the queue (below
     * events and poll; keepalive itself is even lower). See panel_clock.h's
     * own doc comment for why its plain-ACK success reply needs explicit
     * disambiguation from keepalive's ACK, unlike events/poll which never
     * used that frame shape. */
    ats_panel_clock_t        clock;
    bool                     clock_sync_enabled;
    ats_panel_clock_now_cb_t clock_now_cb;
    void                     *clock_now_cb_ctx;
    ats_panel_clock_cb_t     on_clock_result;
    void                     *on_clock_result_ctx;

    /* On-demand/boot-time diagnostics (supply/EOL/DGP/RAS presence) --
     * "Panel status" plan, 2026-08-28. Ticked BELOW clock, ABOVE keepalive:
     * lowest priority besides keepalive itself, since this is read-only
     * background information and must never delay anything security- or
     * state-relevant. See panel_diag.h's own doc comment for why it is a
     * separate module rather than folded into poll (it isn't zone/area
     * data) or clock (unrelated read). */
    ats_panel_diag_t        diag;
    ats_panel_diag_cb_t     on_diag_result;
    void                     *on_diag_result_ctx;

#if CONFIG_ATS_ENABLE_CONTROL
    /* Arm/disarm and zone bypass -- build-time
     * gated (panel_control.h's own top comment), and the ONLY module of
     * the five sharing the READY queue that isn't purely reactive/
     * scheduled: it's driven by external enqueue calls (from MQTT command
     * dispatch, via main.c's panel_task -- see ats_panel_session_control_*()
     * below), not a timer. Sits between events and poll in tick priority:
     * more time-sensitive than periodic status refresh, but must never
     * preempt promptly ACKing an incoming event (the design's own
     * lesson: an unacked event wedges the whole link). */
    ats_panel_control_t      control;
    ats_panel_control_cb_t   on_control_result;
    void                     *on_control_result_ctx;
#endif


    ats_panel_state_cb_t   on_state_change;
    void                   *state_cb_ctx;
} ats_panel_session_t;

/* Fills `s` and leaves it in ATS_PANEL_IDLE. Returns false if `cfg->addr` is
 * not 0-3 or `cfg->password` is not exactly 10 digits. */
bool ats_panel_session_init(ats_panel_session_t *s, const ats_panel_config_t *cfg,
                             const ats_panel_transport_t *transport,
                             ats_panel_state_cb_t on_state_change, void *state_cb_ctx);

/* Begins connecting: sends the wake-up burst and enters ATS_PANEL_WAKEUP.
 * Safe to call again from ATS_PANEL_IDLE only. */
void ats_panel_session_start(ats_panel_session_t *s, int64_t now_ms);

/* Optional: register a callback fired for EVERY decoded event, live or
 * backlog, from ats_panel_session_on_frame() --
 * `ev->is_live` says which. Backlog events are still reported here (useful
 * for logging/verification, e.g. watching the post-reconnect flush) but
 * are deliberately never applied to the model --
 * a future MQTT/notify consumer of the model, not this callback, is what
 * must filter on is_live before treating anything as a live change. Call
 * before start(); a NULL callback (the default) still ACKs and applies
 * live events to the model, just without notifying the caller. */
void ats_panel_session_set_event_cb(ats_panel_session_t *s, ats_panel_events_cb_t cb, void *ctx);

/* Optional: configure periodic zone/area/output status re-polling 
 * (the design notes for outputs), each in seconds, 0 = off (the
 * default if never called -- seed once at READY entry and after every
 * reconnect, never again this session). Call before start(). Enforcing the
 * spec's own 10s floor and 15s "warn in the UI" line is a web/config-layer
 * concern, not this function's -- it accepts whatever it's given. */
void ats_panel_session_set_poll_config(ats_panel_session_t *s, uint16_t zone_interval_s, uint16_t area_interval_s,
                                        uint16_t output_interval_s);

/* Optional: the operator-entered output list (replaces the
 * old fixed 1-16 range, 2026-09-02) -- `count` entries from `list` are
 * copied in (capped at ATS_MODEL_MAX_OUTPUTS by the caller, app_config.h's
 * own field). Call before start(). Replayed into the model on every
 * enter_ready(), same as ats_panel_session_set_area_enable() below. */
void ats_panel_session_set_output_list(ats_panel_session_t *s, const uint8_t *list, uint8_t count);

/* Optional: register a callback fired for every zone/area status this
 * module successfully matched to a known model entry (see
 * ats_panel_poll_cb_t's own doc comment for exactly when). Call before
 * start(). */
void ats_panel_session_set_poll_cb(ats_panel_session_t *s, ats_panel_poll_cb_t cb, void *ctx);

/* the design's "Poll now" button: zeroes both due-times so the next
 * ats_panel_poll_tick() (from the panel task, its normal caller) starts a
 * zone+area cycle immediately, through the same queue/priority/retry
 * machinery any other poll uses -- no new panel-link code. MUST be called
 * only from the panel task, same rule as every other function on this
 * session (this touches s->poll, which panel_poll.c assumes single-owner).
 * A no-op, harmlessly, when the session isn't READY -- s->poll is only
 * ticked in that state anyway. */
void ats_panel_session_poll_now(ats_panel_session_t *s);

/* Optional: configure daily panel clock sync. `enabled`
 * false leaves the module permanently idle (the module itself still gets
 * (re)initialized every READY entry, just never ticks). `now_cb` supplies
 * wall-clock time (net/ats_sntp.c in the real firmware); call before
 * start(). If never called, clock sync is off regardless of app_config's
 * own default -- main.c is expected to always call this once, passing
 * cfg->clock_sync through. */
void ats_panel_session_set_clock_config(ats_panel_session_t *s, bool enabled,
                                         ats_panel_clock_now_cb_t now_cb, void *now_cb_ctx,
                                         ats_panel_clock_cb_t on_result, void *on_result_ctx);

/* "Sync panel clock now" -- always available, unlike arm/disarm/bypass:
 * this writes to the panel but changes no security state and grants no
 * access (same reasoning the reference HA integration's own button.py
 * documents). Zeroes the clock module's due-time so the next
 * ats_panel_clock_tick() starts a sync immediately, through the same
 * queue/priority/retry machinery the daily auto-sync already uses -- no new
 * panel-link code, same idiom as ats_panel_session_poll_now(). MUST be
 * called only from the panel task. A no-op, harmlessly, when the session
 * isn't READY. */
void ats_panel_session_clock_sync_now(ats_panel_session_t *s);

/* Optional: register a callback fired once every diagnostics run completes
 * (panel_diag.h's ats_panel_diag_cb_t). Call before start(). */
void ats_panel_session_set_diag_cb(ats_panel_session_t *s, ats_panel_diag_cb_t cb, void *ctx);

/* "Run diagnosis now" -- same idiom as ats_panel_session_poll_now()/
 * ats_panel_session_clock_sync_now(): arms an immediate run through the
 * normal queue machinery. MUST be called only from the panel task. A
 * no-op, harmlessly, when the session isn't READY. */
void ats_panel_session_diag_now(ats_panel_session_t *s);

#if CONFIG_ATS_ENABLE_CONTROL
/* Optional: register a callback fired for every completed control request
 * (arm/disarm/bypass), success or final failure -- see
 * ats_panel_control_cb_t's own doc comment. Call before start(). */
void ats_panel_session_set_control_cb(ats_panel_session_t *s, ats_panel_control_cb_t cb, void *ctx);

/* Enqueue one control request. MUST be called only from the same task that
 * drives ats_panel_session_tick()/ats_panel_session_on_frame() (the panel
 * task) -- panel_control's own FIFO has no internal
 * locking, by design, exactly like every other panel/ module's state. A
 * caller on a different task (e.g. the MQTT event callback) must hand the
 * request to the panel task via a queue and call these from there, never
 * directly -- see main.c's own control-request queue for the pattern.
 * Returns false (nothing queued -- caller should treat it as an immediate
 * failure, same as a full FIFO) if the session isn't currently READY.
 * Deliberately not queued-until-READY: panel_control is (re)initialized
 * fresh on every READY entry, same as events/poll/clock (a reconnect gets
 * a clean slate), which would silently discard
 * anything queued during a prior disconnected/reconnecting period anyway
 * -- rejecting up front is honest about that instead of pretending the
 * request was accepted. Also returns false if panel_control's own small
 * FIFO (ATS_CONTROL_QUEUE_LEN) is already full. */
bool ats_panel_session_control_arm(ats_panel_session_t *s, uint8_t area, int8_t user_idx);
bool ats_panel_session_control_disarm(ats_panel_session_t *s, uint8_t area, int8_t user_idx);
bool ats_panel_session_control_bypass(ats_panel_session_t *s, uint16_t zone, int8_t user_idx);
bool ats_panel_session_control_unbypass(ats_panel_session_t *s, uint16_t zone, int8_t user_idx);
bool ats_panel_session_control_output_set(ats_panel_session_t *s, uint8_t output, int8_t user_idx);
bool ats_panel_session_control_output_reset(ats_panel_session_t *s, uint8_t output, int8_t user_idx);
#endif


/* Feed one parsed frame received from the panel. The caller's framer must
 * be configured with resp_type == s->resp_type so frame->is_long means
 * what this module expects. */
void ats_panel_session_on_frame(ats_panel_session_t *s, const ats_frame_t *frame, int64_t now_ms);

/* Drive timeouts, retries, idle keepalive and backoff/reconnect. Call
 * whenever no frame arrived before the next thing that might be due (a
 * ~200 ms poll granularity is plenty; nothing here needs finer than
 * whole seconds). */
void ats_panel_session_tick(ats_panel_session_t *s, int64_t now_ms);

static inline ats_panel_state_t ats_panel_session_get_state(const ats_panel_session_t *s) { return s->state; }
static inline int64_t ats_panel_session_get_state_entered_ms(const ats_panel_session_t *s) { return s->state_entered_ms; }
static inline unsigned ats_panel_session_get_reconnect_count(const ats_panel_session_t *s) { return s->reconnect_count; }

/* Valid once discovery has completed (state reaches READY at least once);
 * empty but harmless to read before that. */
static inline const ats_panel_model_t *ats_panel_session_get_model(const ats_panel_session_t *s) { return &s->model; }

/* the alarm-latch design. Seeds the latch from persisted storage --
 * call after ats_panel_session_init() and BEFORE ats_panel_session_start()
 * (Stage 4: before panel_task itself starts, since the NVS read that feeds
 * this must not happen inside panel_task's model-mutex hold, build plan
 * D5). A no-op call with an empty latch (the default -- ats_panel_session_init()'s
 * own memset already leaves `latch` empty) is exactly Stage 3's "nothing
 * persisted yet" behaviour, so Stage 3 needs no caller for this at all. */
/* Per-area "in use" overrides. Applied at every READY
 * entry, right after discovery has repopulated the model and BEFORE the poll
 * is initialised, so the seed sweep already skips disabled areas. Safe to
 * call before start(); both 0 means "derive from zone membership". */
void ats_panel_session_set_area_enable(ats_panel_session_t *s, uint16_t force_on, uint16_t force_off);

void ats_panel_session_set_latch(ats_panel_session_t *s, const ats_alarm_latch_t *l);
static inline const ats_alarm_latch_t *ats_panel_session_get_latch(const ats_panel_session_t *s) { return &s->latch; }

/* Operator recovery path (build plan D9): clears .alarm on every zone
 * currently in the model and empties the latch, so a wrong latch does not
 * survive the next rediscovery either. MUST be called only from the task
 * that drives this session (same rule as ats_panel_session_poll_now()) and,
 * unlike poll_now(), the caller must hold whatever mutex protects concurrent
 * reads of the model -- this mutates zone state directly. */
void ats_panel_session_clear_latch(ats_panel_session_t *s);

#ifdef __cplusplus
}
#endif
