#pragma once

/* Daily panel clock sync
 * (`CMD 0x18` write).
 *The panel has no NTP and drifts ~3.6s/day; a stale clock silently
 * mislabels the whole event log, which is what gets read after an incident.
 * This is **the only panel write enabled by default** (confirmed with the maintainer,
 * 2026-08-13) -- it touches nothing but the clock register.
 *
 * This module is deliberately ignorant of where wall-clock time comes from:
 * the caller supplies it via a callback (ats_panel_clock_now_cb_t) that
 * returns false when no trusted time is available yet (e.g. SNTP hasn't
 * synced). That keeps this module portable/host-testable -- a host test
 * injects canned times with no ESP-IDF/SNTP dependency; the real firmware's
 * callback (net/ats_sntp.c) wraps localtime() plus a "has SNTP synced" flag.
 *
 * Runs through the caller-owned single-slot command queue (panel_cmd.h), as
 * the LOWEST-priority READY-state queue user -- shares the same ownership-
 * routing contract as panel_events.h/panel_poll.h: ats_panel_clock_is_waiting()
 * must be checked before the caller consumes a queue timeout or a plain-ACK
 * frame (the clock write's own success reply is indistinguishable in shape
 * from keepalive's ACK -- both are a bare TYPE 0x41 short frame -- so the
 * caller must ask this module first, exactly the same idiom already used to
 * disambiguate events'/poll's timeouts from keepalive's).
 *
 * Each sync is two requests, not one: a `CMD 0x25` Mode A register-0x18
 * READ of the panel's own current clock (the
 * exact mechanism panel_events.c already uses for the backlog cutoff t0),
 * immediately followed by the `CMD 0x18` WRITE. The read exists purely to
 * measure drift -- how far the panel's clock had wandered from the trusted
 * wall-clock value BEFORE this sync corrected it -- which the result
 * callback reports as `skew_seconds` (positive = panel was running fast,
 * negative = panel was running slow). If the read fails after its own 3
 * attempts, the write still proceeds (keeping the clock accurate is the
 * primary goal; the skew measurement is a diagnostic bonus) and the result
 * callback reports `skew_known = false`.
 *
 * Portable C, no ESP-IDF dependency, host-testable exactly like
 * panel_discovery/panel_events/panel_poll (test/host/test_panel_clock.c).
 */

#include <stdbool.h>
#include <stdint.h>

#include "ats_datetime.h"
#include "ats_frame.h"
#include "ats_panel_transport.h"
#include "panel_cmd.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Returns true and fills *out with the current wall-clock time (LOCAL time,
 * matching what the panel itself stores) if trusted
 * time is available; false (out untouched) if not, in which case this
 * module tries again next tick without consuming the shared queue slot.
 * `out->flag` is not read by the caller of this callback -- panel_clock.c
 * always forces it true itself before writing. */
typedef bool (*ats_panel_clock_now_cb_t)(void *ctx, ats_datetime_t *out);

/* Fired after every completed sync attempt: ok=true once the WRITE was
 * ACKed, false if it never was after ATS_CLOCK_MAX_ATTEMPTS attempts.
 * `skew_known`/`skew_seconds` report the READ phase's own result
 * independently of `ok` -- a successful read followed by a failed write
 * still reports skew_known=true (the measurement is real even if the
 * correction didn't land). Purely a logging/verification/MQTT-publish
 * hook, mirroring on_event/on_result elsewhere -- the next sync is
 * scheduled for +24h either way. */
typedef void (*ats_panel_clock_cb_t)(void *ctx, bool ok, const ats_datetime_t *written,
                                      bool skew_known, int32_t skew_seconds);

typedef enum {
    ATS_CLOCK_PHASE_READ = 0,  /* measuring drift before correcting it */
    ATS_CLOCK_PHASE_WRITE,
} ats_clock_phase_t;

typedef struct {
    uint8_t                  cmd_type;
    ats_panel_transport_t    transport;
    ats_panel_cmd_t          *cmd;   /* shared single-slot queue, owned by the caller */

    bool                      enabled;
    ats_panel_clock_now_cb_t  now_cb;
    void                      *now_cb_ctx;
    ats_panel_clock_cb_t      on_result;
    void                      *on_result_ctx;

    int64_t                   due_ms; /* 0 at init -- due immediately once enabled+time known */

    ats_clock_phase_t         phase;
    bool                      pending_send;
    int64_t                   pending_until_ms;
    ats_datetime_t            pending_write; /* trusted wall-clock value, latched at arm-time */

    bool                      skew_known;
    int32_t                   skew_seconds; /* panel's own clock minus pending_write, seconds */

    bool                      awaiting_response;
    unsigned                  req_attempt; /* 0..2, per-request timeout retry, reset between phases */
} ats_panel_clock_t;

void ats_panel_clock_init(ats_panel_clock_t *c, uint8_t cmd_type,
                           const ats_panel_transport_t *transport, ats_panel_cmd_t *cmd,
                           bool enabled, ats_panel_clock_now_cb_t now_cb, void *now_cb_ctx,
                           ats_panel_clock_cb_t on_result, void *on_result_ctx);

/* Feed one parsed frame received from the panel while READY, but only after
 * confirming (via ats_panel_clock_is_waiting()) that this module, not
 * keepalive, is the current claimant of a plain ACK reply -- see the header
 * comment above. Anything that isn't the expected reply is ignored without
 * disturbing an outstanding claim, same rule as every other panel/ module. */
void ats_panel_clock_on_frame(ats_panel_clock_t *c, const ats_frame_t *frame, int64_t now_ms);

/* Drives the deferred-send settle delay and starts a due sync (reads
 * wall-clock time via now_cb; if it returns false, silently retries next
 * tick without arming a send) whenever the shared queue is free and this
 * module has nothing already in flight. No-op entirely if !enabled. */
void ats_panel_clock_tick(ats_panel_clock_t *c, int64_t now_ms);

/* True while this module currently owns the shared queue for a reply --
 * check BEFORE calling ats_panel_cmd_check_timeout() or treating a plain-ACK
 * frame as keepalive's, and route to ats_panel_clock_on_timeout()/
 * ats_panel_clock_on_frame() here only if this was true beforehand. */
static inline bool ats_panel_clock_is_waiting(const ats_panel_clock_t *c) { return c->awaiting_response; }

/* Broader than ats_panel_clock_is_waiting() -- true for the whole span of a
 * sync attempt, including the armed-but-not-yet-sent settle window. Same
 * role as ats_panel_poll_owns_slot()/ats_panel_events_owns_slot(): the
 * caller must not let keepalive (or any lower-priority module) arm a send
 * while this is true. */
static inline bool ats_panel_clock_owns_slot(const ats_panel_clock_t *c)
{
    return c->pending_send || c->awaiting_response;
}

/* Call when ats_panel_cmd_check_timeout() returned true AND
 * ats_panel_clock_is_waiting() was true beforehand. Retries the SAME
 * latched wall-clock value (not a fresh now_cb() read) up to
 * ATS_CLOCK_MAX_ATTEMPTS total, then gives up and reschedules for +24h --
 * a missed clock sync is not worth stalling or spamming retries over
 * (the design's whole point is bounding drift, not perfection). */
void ats_panel_clock_on_timeout(ats_panel_clock_t *c, int64_t now_ms);

#ifdef __cplusplus
}
#endif
