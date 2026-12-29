#pragma once

/* On-demand/boot-time read-only panel diagnostics -- firmware plan "Panel
 * status: fault entities, on-demand diagnostics, manual clock sync",
 * 2026-08-28. Ports an earlier Python client's
 * `run_diagnosis()` reads into the bridge itself: supply voltage/current
 * (and the derived on-battery flag), per-zone EOL resistance, and DGP/RAS
 * presence. Deliberately NOT the zone-presence sweep (`CMD 0x86/0x87`) --
 * ATS Connect already knows every zone from its own table discovery, so
 * that sweep would be redundant here (it exists in the reference
 * implementation to find zones with no other source of truth).
 *
 * Same shape as panel_clock.c: a multi-phase, single-outstanding-request
 * module sharing the session's one ats_panel_cmd_t slot, portable/host-
 * testable, no ESP-IDF dependency. Three phases in sequence -- SUPPLY_EOL
 * (`CMD 0x25` payload `0x72`, reply `CMD 0x72`), DGP_PRESENCE (`CMD 0x64`
 * payload `01 10`, reply `CMD 0x65`), RAS_PRESENCE (`CMD 0x62` payload
 * `01 10`, reply `CMD 0x63`) -- each independently retried up to
 * ATS_DIAG_MAX_ATTEMPTS times and then simply skipped, same "an unanswered
 * request does not poison the session" tolerance panel_poll.c already
 * applies to one bad zone chunk.
 *
 * Supply, per-zone EOL, and (2026-08-28) DGP status record byte 1 bit 0
 * (`dgp_battery_missing`, Confirmed) are all written
 * directly into the model (mirrors panel_poll.c's own direct model writes)
 * -- battery-missing is the one DGP fault family with a confirmed
 * poll-based decode, so this module sets it authoritatively, the same
 * standing the zone status poll has over the zone alarm latch. Plain
 * presence (which devices exist at all, for the OTHER four DGP fault
 * families and RAS) is NOT written here -- creating their MQTT fault
 * entities from raw presence is main.c/mqtt_publisher.c's job, which this
 * portable module must stay ignorant of -- it is handed to the caller
 * through on_result instead.
 *
 * Wired into panel_session.h/.c as a fifth READY-state module, ticked BELOW
 * panel_clock and ABOVE keepalive -- lowest priority besides keepalive
 * itself. Diagnostics must never delay an event ACK, a control send, a
 * poll, or the daily clock sync.
 *
 * Runs once per READY entry (same "due_ms = 0 at init" seed-sweep pattern
 * poll/clock already use, so a reconnect gets fresh diagnostics too) and
 * on demand via ats_panel_diag_trigger_now(). Does NOT repeat periodically
 * within a session -- once a run completes (or exhausts every phase's
 * retries), due_ms is parked at INT64_MAX until the next READY entry or an
 * explicit trigger.
 *
 * Portable C, no ESP-IDF dependency, host-testable
 * (test/host/test_panel_diag.c).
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

/* Device numbers 1..16 -- matches ats_monitor.py's read_device_status()
 * request range (`01 10`), which is itself what Titan's own "diagnose
 * systeem" queries. */
#define ATS_DIAG_MAX_DEVICES 16

typedef enum {
    ATS_DIAG_PHASE_IDLE = 0,
    ATS_DIAG_PHASE_SUPPLY_EOL,
    ATS_DIAG_PHASE_DGP_PRESENCE,
    ATS_DIAG_PHASE_RAS_PRESENCE,
} ats_diag_phase_t;

/* Fired once every triggered run completes, success or not -- mirrors
 * panel_clock's finish_sync() always calling on_result regardless of `ok`,
 * so the caller never needs special-case "no callback happened" handling.
 *
 * `supply_ok` is false if the CMD 0x72 phase never got a usable reply
 * (skew_known-style: the rest of the run still happened). `dgp_present`/
 * `ras_present` are ATS_DIAG_MAX_DEVICES-long, indexed by (device number -
 * 1); `dgp_count`/`ras_count` are how many of those entries are valid
 * (0 if that phase never got a usable reply). Per-zone EOL resistance and
 * the supply reading itself are already in the model by the time this
 * fires (this module writes them directly, like panel_poll.c writes zone/
 * area status) -- this callback exists for the data the model has no field
 * for: which devices are present, so the caller can create their fault
 * entities. */
typedef void (*ats_panel_diag_cb_t)(void *ctx, bool supply_ok, int32_t supply_mv, int32_t supply_ma,
                                     const bool *dgp_present, unsigned dgp_count,
                                     const bool *ras_present, unsigned ras_count);

typedef struct {
    uint8_t                cmd_type;
    ats_panel_transport_t  transport;
    ats_panel_cmd_t        *cmd;   /* shared single-slot queue, owned by the caller */
    ats_panel_model_t      *model;

    ats_panel_diag_cb_t     on_result;
    void                    *on_result_ctx;

    int64_t                 due_ms; /* 0 at init -- due immediately; INT64_MAX = not scheduled */
    ats_diag_phase_t        phase;

    bool                    supply_ok;
    int32_t                 supply_mv;
    int32_t                 supply_ma;

    bool                    dgp_present[ATS_DIAG_MAX_DEVICES];
    unsigned                 dgp_count;
    bool                    ras_present[ATS_DIAG_MAX_DEVICES];
    unsigned                 ras_count;

    bool                    pending_send;
    int64_t                 pending_until_ms;

    bool                    awaiting_response;
    unsigned                 req_attempt; /* 0..2, per-phase timeout retry, reset between phases */
} ats_panel_diag_t;

void ats_panel_diag_init(ats_panel_diag_t *d, uint8_t cmd_type,
                          const ats_panel_transport_t *transport, ats_panel_cmd_t *cmd,
                          ats_panel_model_t *model, ats_panel_diag_cb_t on_result, void *on_result_ctx);

/* Feed one parsed frame received from the panel while READY, same
 * ignore-unless-it's-mine discipline as every other panel/ module. */
void ats_panel_diag_on_frame(ats_panel_diag_t *d, const ats_frame_t *frame, int64_t now_ms);

/* Drives the deferred-send settle delay and starts a due run whenever the
 * shared queue is free and this module has nothing already in flight. */
void ats_panel_diag_tick(ats_panel_diag_t *d, int64_t now_ms);

/* Call when ats_panel_cmd_check_timeout() returned true AND
 * ats_panel_diag_is_waiting() was true beforehand. Retries the current
 * phase up to ATS_DIAG_MAX_ATTEMPTS times, then skips it (that phase's data
 * stays absent/unknown) and moves to the next. */
void ats_panel_diag_on_timeout(ats_panel_diag_t *d, int64_t now_ms);

/* Arms an immediate run, same idiom as ats_panel_session_poll_now() --
 * caller (panel_task, via ats_panel_session_diag_now()) just zeroes
 * due_ms. A no-op, harmlessly, if a run is already in flight. */
static inline void ats_panel_diag_trigger_now(ats_panel_diag_t *d) { d->due_ms = 0; }

/* True while this module currently owns the shared queue for a reply --
 * check BEFORE calling ats_panel_cmd_check_timeout() and route a timeout
 * here via ats_panel_diag_on_timeout() only if this was true beforehand. */
static inline bool ats_panel_diag_is_waiting(const ats_panel_diag_t *d) { return d->awaiting_response; }

/* Broader than ats_panel_diag_is_waiting() -- true for the whole span of a
 * run, including the armed-but-not-yet-sent settle window. Same role as
 * ats_panel_clock_owns_slot(): the caller must not let keepalive (or any
 * lower-priority module) arm a send while this is true. */
static inline bool ats_panel_diag_owns_slot(const ats_panel_diag_t *d)
{
    return d->pending_send || d->awaiting_response;
}

#ifdef __cplusplus
}
#endif
