#pragma once

/* Zone and area status polling
 * (zone status, `CMD 0x09`/`0x0A`) and the design notes (area status, `CMD 0x60`/`0x61`).
 *
 *Periodic polling is OFF by default: the event stream is the
 * source of truth for changes, and continuous polling only adds load and
 * risk to a half-duplex link the panel lets one client use. What polling
 * *is* for is seeding initial state -- without it, every zone/area reads
 * "unknown" until something happens to it, so both are read once right
 * when this module starts (its own `*_due_ms` fields start at 0, i.e.
 * "due immediately") and, only if the corresponding interval is
 * configured non-zero, again on that interval thereafter.
 *
 * Zones and areas are two INDEPENDENT schedules (separate config knobs,
 * `poll_zone_s`/`poll_area_s`) but never run at the same time -- both a
 * zone-range chunk and an area query are ordinary requests on the same
 * half-duplex link, so this module's own single "activity" only ever
 * drives one cycle (all zone chunks, or all areas) to completion before
 * considering the other.
 *
 * Runs through the caller-owned single-slot command queue (panel_cmd.h),
 * sharing it with panel_events during READY -- same ownership-routing
 * contract as panel_events.h: ats_panel_poll_is_waiting() must be checked
 * before the caller consumes a queue timeout, and routed here via
 * ats_panel_poll_on_timeout() only if this module owned it.
 *
 * Portable C, no ESP-IDF dependency, host-testable exactly like
 * panel_discovery/panel_events (test/host/test_panel_poll.c).
 */

#include <stdbool.h>
#include <stdint.h>

#include "ats_frame.h"
#include "ats_panel_transport.h"
#include "panel_cmd.h"
#include "panel_model.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ATS_POLL_ACT_NONE = 0,
    ATS_POLL_ACT_ZONES,
    ATS_POLL_ACT_AREAS,
    ATS_POLL_ACT_OUTPUTS,
} ats_poll_activity_t;

/* What ats_panel_poll_cb_t's result is about -- was a bare `bool is_zone`
 * until outputs made it a three-way choice, 2026-09-02. */
typedef enum {
    ATS_POLL_KIND_ZONE = 0,
    ATS_POLL_KIND_AREA,
    ATS_POLL_KIND_OUTPUT,
} ats_poll_kind_t;

/* Unsettled-area follow poll. Compile-time, not
 * configurable: a customer cannot usefully answer "how fast should the bridge
 * track an exit delay it did not know was running".
 *
 * FAST_MS applies while the transition is plausibly still in progress
 * (FAST_COUNT polls, so ~1 minute, comfortably longer than a typical exit
 * delay), then SLOW_MS, then the whole thing STOPS at MAX_MS. Stopping is the
 * correct end state, not an error -- an area stuck in `arming` is visible in
 * HA and on /status, whereas a bridge polling a live panel every 5 s forever
 * is the failure the design notes exists to prevent. */
#define ATS_POLL_FOLLOW_FAST_MS    5000
#define ATS_POLL_FOLLOW_FAST_COUNT 12
#define ATS_POLL_FOLLOW_SLOW_MS    15000
#define ATS_POLL_FOLLOW_MAX_MS     (5 * 60 * 1000)

/* Fired once for every zone/area this module successfully matched to a
 * known model entry and applied a status byte to (i.e. ats_model_apply_*
 * returned true) -- not for bytes covering an unprogrammed slot, and not
 * on a skipped/timed-out request. Purely a logging/verification hook for
 * now (the design's own acceptance-test method, mirroring
 * panel_events' on_event); MQTT/web, later steps, will read the model
 * directly rather than through this. */
typedef void (*ats_panel_poll_cb_t)(void *ctx, ats_poll_kind_t kind, uint16_t number, uint8_t status_byte);

typedef struct {
    uint8_t                cmd_type;
    ats_panel_transport_t  transport;
    ats_panel_cmd_t        *cmd;   /* shared single-slot queue, owned by the caller */
    ats_panel_model_t      *model;

    ats_panel_poll_cb_t     on_result;
    void                    *on_result_ctx;

    uint16_t                zone_interval_s; /* 0 = seed once, never again this session */
    uint16_t                area_interval_s;
    uint16_t                output_interval_s;
    int64_t                 zone_due_ms;     /* 0 at init -- due immediately (the startup seed) */
    int64_t                 area_due_ms;
    int64_t                 output_due_ms;

    ats_poll_activity_t     activity;

    /* Zone cycle state, valid while activity == ATS_POLL_ACT_ZONES. A
     * cycle covers [lowest, highest] known zone NUMBER (not a count)
 * in chunks capped well under the panel's ~122
     * byte reply limit. */
    uint16_t                zone_range_end;
    uint16_t                zone_chunk_start;
    uint16_t                zone_chunk_end;

    /* Area cycle state, valid while activity == ATS_POLL_ACT_AREAS -- one
     * request per area, sequential ("no bulk/multi-area
     * query exists"), walking model->areas[] by index. */
    unsigned                 area_cycle_index;
    unsigned                 area_cycle_stop_index; /* inclusive; == area_cycle_index for a follow poll */
    bool                     area_cycle_is_follow;  /* completing must reschedule follow_due_ms, not area_due_ms */

    /* Output cycle state, valid while activity == ATS_POLL_ACT_OUTPUTS -- one
     * request per output, sequential, walking model->outputs[] by index.
     * Same shape as the area cycle above, minus follow-poll (outputs have no
     * unsettled/transitional state analogous to an exit delay). */
    unsigned                 output_cycle_index;
    unsigned                 output_cycle_stop_index; /* inclusive */

    /* Unsettled-area follow poll. State-driven: `follow_due_ms` is
     * armed whenever any area fails ats_model_area_is_settled(), including an
     * exit delay this session never witnessed the start of (a reconnect
     * mid-delay), which is the case an event-triggered design misses. */
    int64_t                  follow_due_ms;      /* INT64_MAX = not following */
    int64_t                  follow_started_ms;
    unsigned                 follow_polls;
    /* Latched once this session has stopped following the CURRENT unsettled
     * period -- either the MAX_MS cap expired or 16c's quiet window preempted
     * it. Without this, the state-driven re-arm in tick() would restart the
     * poll on the very next tick, since the area is still unsettled: the
     * give-up would be a no-op and the cap meaningless. Cleared only when
     * every area is settled again, so the next exit delay follows normally. */
    bool                     follow_abandoned;

    bool                    pending_send;
    int64_t                 pending_until_ms;

    bool                    awaiting_response;
    unsigned                 req_attempt; /* 0..2, per-request timeout retry */
} ats_panel_poll_t;

void ats_panel_poll_init(ats_panel_poll_t *p, uint8_t cmd_type,
                          const ats_panel_transport_t *transport,
                          ats_panel_cmd_t *cmd, ats_panel_model_t *model,
                          uint16_t zone_interval_s, uint16_t area_interval_s,
                          uint16_t output_interval_s,
                          ats_panel_poll_cb_t on_result, void *on_result_ctx);

/* Feed one parsed frame received from the panel while READY. Anything that
 * isn't the current cycle's expected reply is ignored without disturbing
 * an outstanding claim, same rule as every other panel/ module. */
void ats_panel_poll_on_frame(ats_panel_poll_t *p, const ats_frame_t *frame, int64_t now_ms);

/* Drives the deferred-send settle delay and starts the next due cycle
 * (zones take priority over areas when both are due) whenever the shared
 * queue is free and this module has nothing already in flight. */
void ats_panel_poll_tick(ats_panel_poll_t *p, int64_t now_ms);

/* Stop any follow poll now and do not resume -- the design's
 * precedence rule. Called when an `alarm`-class event or an entry delay
 * arrives: the design's quiet window outranks this feature, and an exit delay
 * interrupted by an alarm has bigger news to carry than its own expiry. Safe
 * to call when no follow poll is running. Does not abort a request already in
 * flight -- that would leave the shared queue claimed; the cycle finishes and
 * simply does not reschedule. */
void ats_panel_poll_follow_stop(ats_panel_poll_t *p);

/* True while a follow poll is scheduled. Exposed for tests and diagnostics. */
static inline bool ats_panel_poll_is_following(const ats_panel_poll_t *p) { return p->follow_due_ms != INT64_MAX; }

/* True while this module currently owns the shared queue -- check BEFORE
 * calling ats_panel_cmd_check_timeout() and route a timeout here via
 * ats_panel_poll_on_timeout() only if this was true beforehand. */
static inline bool ats_panel_poll_is_waiting(const ats_panel_poll_t *p) { return p->awaiting_response; }

/* Broader than ats_panel_poll_is_waiting() -- true for the whole span of a
 * cycle, including the armed-but-not-yet-sent settle window. The caller
 * (panel_session.c) must not tick this module at all while
 * ats_panel_events_owns_slot() is true (see that function's own doc
 * comment for why), and conversely must not let events arm a NEW send
 * while this is true either -- panel_session.c's READY-tick dispatch
 * enforces the first half by construction (always ticks events first,
 * only ticks this module when events just reported idle); this accessor
 * is what a symmetric check on the events side would use, though the
 * current ordering (events always goes first) makes that direction of
 * ordering enforce itself without needing events to call this. Exposed
 * for tests and for any future caller that composes ownership differently. */
static inline bool ats_panel_poll_owns_slot(const ats_panel_poll_t *p) { return p->activity != ATS_POLL_ACT_NONE; }

/* Call when ats_panel_cmd_check_timeout() returned true AND
 * ats_panel_poll_is_waiting() was true beforehand. Retries the same
 * chunk/area up to 3 times total, then skips it (logs nothing itself --
 * the model simply keeps its last-known value for that one zone/area)
 * and moves on rather than stalling the whole cycle over one bad request. */
void ats_panel_poll_on_timeout(ats_panel_poll_t *p, int64_t now_ms);

#ifdef __cplusplus
}
#endif
