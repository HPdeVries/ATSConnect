#pragma once

/* Arm/disarm and zone bypass ("Control gating")
 *  (arm/disarm, `CMD 0x02` actions `0x09`/`0x05`) and
 * the design notes (bypass, actions `0x03`/`0x04`).
 *BUILD-TIME GATED, deliberately at the file level, not just at call
 * sites: everything below is wrapped in `#if CONFIG_ATS_ENABLE_CONTROL`.
 * When that Kconfig option is off (`main/Kconfig.projbuild`), this
 * translation unit compiles to nothing -- no functions, no strings, zero
 * bytes contributed to the final image -- so a "read-only" product variant
 * can be a build option, not just a runtime promise (the design notes point 1).
 * The header's declarations stay visible either way so callers
 * (panel_session.h) don't need their own matching `#if` around every
 * struct member -- only around the few lines that actually CALL into this
 * module (see panel_session.c's own `#if CONFIG_ATS_ENABLE_CONTROL` blocks
 * for the other half of this gate).
 *
 * The runtime gate (config's control_enabled, default false) is entirely
 * independent of this and lives above this module -- main.c only ever
 * enqueues a request when BOTH gates pass ("Command topics are
 * subscribed only when both hold"); this module itself has no opinion on
 * the runtime flag at all, it just executes whatever it's handed.
 *
 * One command per area/zone, exactly like the vendor's own client (Titan
 * loops one `LEN=2` arm/disarm per area even when asked to do several at
 * once -- confirmed live, the `LEN=5` bitmask form is
 * REJECTED by a real panel). A small FIFO (not a single slot) exists
 * because MQTT can hand this module several requests in the same instant
 * (e.g. an HA "disarm all areas" script firing N `area/<n>/set` publishes
 * back to back) -- they queue and drain one at a time through the shared
 * command queue, same one-at-a-time discipline as everything else in
 * `panel/`.
 *
 * Runs through the caller-owned single-slot command queue (panel_cmd.h),
 * inserted into the READY-state priority chain between events and poll
 * (panel_session.c): user-initiated control is more time-sensitive than
 * periodic status polling, but must never preempt promptly ACKing an
 * incoming event (an unacked event wedges the whole link -- the design's
 *  hard-won lesson from this same project, days earlier).
 *
 * Portable C, no ESP-IDF dependency, host-testable exactly like every
 * other panel/ module (test/host/test_panel_control.c).
 */

/* CONFIG_ATS_ENABLE_CONTROL comes from main/Kconfig.projbuild, via the
 * generated sdkconfig.h ESP-IDF puts on every component's include path.
 * test/host/sdkconfig.h is a tiny stand-in (always defines it to 1) so
 * this #include resolves identically in both builds -- host tests always
 * exercise the real control logic; the build-time gate is a
 * product-shipping concern, not a testing one. */
#include "sdkconfig.h"

#if CONFIG_ATS_ENABLE_CONTROL

#include <stdbool.h>
#include <stdint.h>

#include "ats_frame.h"
#include "ats_panel_transport.h"
#include "panel_cmd.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ATS_CONTROL_NONE = 0,
    ATS_CONTROL_ARM,
    ATS_CONTROL_DISARM,
    ATS_CONTROL_BYPASS,
    ATS_CONTROL_UNBYPASS,
    /* Output ("uitgang") SET/RESET -- CMD 0x03, NOT the
     * shared CMD 0x02 the four actions above use. `target` carries the
     * output number (1-based, one of app_config.h's operator-entered
     * output_list). Unlike
     * arm/disarm/bypass, never gated through control_auth.c -- see
     * app_config.h's control_output_enabled comment. */
    ATS_CONTROL_OUTPUT_SET,
    ATS_CONTROL_OUTPUT_RESET,
} ats_control_action_t;

/* Fired once per request, success or final give-up: `ok` is true on a
 * plain ACK, false on either an explicit `TYPE 0x43` command-rejected
 * reply (treated as an immediate, definitive no,
 * same discipline panel_discovery already applies to `TYPE 0x47`) or a
 * timeout after ATS_CONTROL_MAX_ATTEMPTS. Never fired for a request
 * dropped by ats_panel_control_enqueue_*() returning false (queue full) --
 * that's the caller's own signal to log/report immediately, there's
 * nothing to retry.
 *
 * `user_idx` is an OPAQUE caller-supplied tag, echoed back unchanged --
 * this module has no idea what it means (control_auth.h's own layering
 * requirement: panel_control knows nothing about PINs). The caller
 * (main.c) uses it to attribute the eventual control/result publish to
 * whichever of its 5 configured control users authorized the request;
 * -1 means "no identity" and is never interpreted here either. */
typedef void (*ats_panel_control_cb_t)(void *ctx, ats_control_action_t action,
                                        uint16_t target, bool ok, int8_t user_idx);

#define ATS_CONTROL_QUEUE_LEN 8

typedef struct {
    ats_control_action_t action;
    uint16_t              target; /* area number (arm/disarm) or zone number (bypass) */
    int8_t                 user_idx; /* opaque, see ats_panel_control_cb_t's own comment */
} ats_control_request_t;

typedef struct {
    uint8_t                cmd_type;
    ats_panel_transport_t  transport;
    ats_panel_cmd_t        *cmd;   /* shared single-slot queue, owned by the caller */

    ats_panel_control_cb_t on_result;
    void                    *on_result_ctx;

    ats_control_request_t  queue[ATS_CONTROL_QUEUE_LEN];
    unsigned                queue_head;
    unsigned                queue_count;

    ats_control_request_t  current;
    bool                    has_current;

    bool                    pending_send;
    int64_t                 pending_until_ms;

    bool                    awaiting_response;
    unsigned                req_attempt; /* 0..2, per-request timeout retry */
} ats_panel_control_t;

void ats_panel_control_init(ats_panel_control_t *c, uint8_t cmd_type,
                             const ats_panel_transport_t *transport, ats_panel_cmd_t *cmd,
                             ats_panel_control_cb_t on_result, void *on_result_ctx);

/* Enqueues one request. Returns false (nothing queued, no callback fires)
 * if the queue is already full -- the caller should treat that the same
 * as an immediate failure. `area`/`zone` are panel numbers, 1-based.
 * `user_idx` is opaque -- see ats_panel_control_cb_t's own comment. */
bool ats_panel_control_enqueue_arm(ats_panel_control_t *c, uint8_t area, int8_t user_idx);
bool ats_panel_control_enqueue_disarm(ats_panel_control_t *c, uint8_t area, int8_t user_idx);
bool ats_panel_control_enqueue_bypass(ats_panel_control_t *c, uint16_t zone, int8_t user_idx);
bool ats_panel_control_enqueue_unbypass(ats_panel_control_t *c, uint16_t zone, int8_t user_idx);
bool ats_panel_control_enqueue_output_set(ats_panel_control_t *c, uint8_t output, int8_t user_idx);
bool ats_panel_control_enqueue_output_reset(ats_panel_control_t *c, uint8_t output, int8_t user_idx);

/* Feed one parsed frame received from the panel while READY, but only
 * after confirming (via ats_panel_control_is_waiting()) that this module,
 * not keepalive, is the current claimant of a plain ACK reply -- same
 * disambiguation idiom as panel_clock's WRITE phase, since a bare
 * `TYPE 0x41` is indistinguishable in shape from keepalive's own ACK. */
void ats_panel_control_on_frame(ats_panel_control_t *c, const ats_frame_t *frame, int64_t now_ms);

/* Drives the deferred-send settle delay and, whenever the shared queue is
 * free and nothing is already in flight, pops and sends the next queued
 * request. No-op if the queue is empty. */
void ats_panel_control_tick(ats_panel_control_t *c, int64_t now_ms);

/* True while this module currently owns the shared queue for a reply --
 * check BEFORE calling ats_panel_cmd_check_timeout() or treating a
 * plain-ACK frame as keepalive's, and route to
 * ats_panel_control_on_timeout()/ats_panel_control_on_frame() here only if
 * this was true beforehand. */
static inline bool ats_panel_control_is_waiting(const ats_panel_control_t *c) { return c->awaiting_response; }

/* Broader than ats_panel_control_is_waiting() -- true for the whole span
 * of an in-flight request, including the armed-but-not-yet-sent settle
 * window. Deliberately NOT true just because the queue is non-empty: a
 * queued-but-not-yet-started request doesn't own the shared slot, it's
 * simply waiting its turn behind whatever higher-priority module (events)
 * currently does -- same role as ats_panel_poll_owns_slot()/
 * ats_panel_events_owns_slot(). */
static inline bool ats_panel_control_owns_slot(const ats_panel_control_t *c)
{
    return c->pending_send || c->awaiting_response;
}

/* Call when ats_panel_cmd_check_timeout() returned true AND
 * ats_panel_control_is_waiting() was true beforehand. Retries the SAME
 * request up to ATS_CONTROL_MAX_ATTEMPTS total, then gives up on it
 * (fires on_result with ok=false) and moves on to the next queued request,
 * if any -- one bad request must never stall the rest of the queue. */
void ats_panel_control_on_timeout(ats_panel_control_t *c, int64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_ATS_ENABLE_CONTROL */
