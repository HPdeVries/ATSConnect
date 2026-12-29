#pragma once

/* The single-slot request/response gate, a hard
 * requirement: "the panel stops responding entirely -- not just to the
 * offending command -- if a second request is sent before the first is
 * answered." Every request path in panel/ (handshake steps, keepalive, and
 * later discovery/polling/control) must go through one of these.
 *
 * Deliberately minimal: this only enforces "one outstanding request at a
 * time" plus a timeout. What counts as "the response" is command-specific
 * (the login step's short ACK vs. node-type's ACK-then-separate-response
 * vs. a table read's possible multi-record reply) and is owned by the
 * caller (panel_session today; panel_discovery/panel_cmd's future callers
 * later) -- this module doesn't try to guess it.
 *
 * Pure C, no ESP-IDF dependency, so it can be built and tested on the host.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool     busy;
    uint8_t  seq;         /* SEQ of the outstanding request, valid only while busy */
    int64_t  sent_at_ms;
    int64_t  timeout_ms;
} ats_panel_cmd_t;

void ats_panel_cmd_init(ats_panel_cmd_t *q);

/* Marks the slot busy for `seq`, sent at `now_ms`, due within `timeout_ms`.
 * Returns false (and changes nothing) if the slot is already busy -- the
 * caller must wait for ats_panel_cmd_release() or a timeout before trying
 * again. Does not itself write to the transport; the caller sends the
 * frame and then claims the slot (or claims it first -- order doesn't
 * matter, this is just bookkeeping). */
bool ats_panel_cmd_claim(ats_panel_cmd_t *q, uint8_t seq, int64_t now_ms, int64_t timeout_ms);

/* Frees the slot. The caller decides when it's truly done with a request's
 * response cycle (e.g. after node-type's ACK it stays busy waiting for the
 * separate response; only that response releases it). */
void ats_panel_cmd_release(ats_panel_cmd_t *q);

/* Resets the timeout clock without releasing the slot -- for a multi-phase
 * exchange like node-type's "ACK now, real response later",
 * so the delayed response gets its own full timeout window rather
 * than inheriting whatever was left when the ACK arrived. No-op if not
 * busy. */
void ats_panel_cmd_extend(ats_panel_cmd_t *q, int64_t now_ms);

static inline bool ats_panel_cmd_is_busy(const ats_panel_cmd_t *q) { return q->busy; }

/* True if `seq` matches the outstanding request (always false if not
 * busy). Use this to decide whether an incoming frame belongs to the
 * request currently occupying the slot. */
bool ats_panel_cmd_matches(const ats_panel_cmd_t *q, uint8_t seq);

/* If busy and the timeout has elapsed, frees the slot and returns true (the
 * caller should treat this as "no reply" and decide whether to retry).
 * Returns false otherwise (including when not busy). */
bool ats_panel_cmd_check_timeout(ats_panel_cmd_t *q, int64_t now_ms);

#ifdef __cplusplus
}
#endif
