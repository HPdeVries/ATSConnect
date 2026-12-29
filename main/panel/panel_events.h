#pragma once

/* Live event stream (flow, payload
 * layout, DATA1 registry) and the design notes (timestamp decode, escaped
 * codes).
 *Decodes unsolicited `CMD 0x0F` frames, ACKs every one (`TYPE 0x73`), and
 * applies the backlog rule: a freshly connected client receives a burst of
 * stored history before the panel signals `TYPE 0x45` ("batch complete"),
 * and that history must never be replayed into current state or surfaced
 * as a live change -- getting this wrong means every reboot re-fires old
 * alarms, the worst possible bug for a notification product.
 *
 * Runs entirely through the caller-owned single-slot command queue
 * (panel_cmd.h), sharing it with panel_session's keepalive during READY.
 * Two things can each be waiting on that queue at a time, but never both:
 * the one-shot "what time does the panel think it is" read used to seed
 * the backlog cutoff, and the "waiting for whatever comes after my last
 * ACK" gap. The caller must route timeouts back in via
 * ats_panel_events_on_timeout() -- see its own doc comment for why this
 * can't just call ats_panel_cmd_check_timeout() itself.
 *
 * Portable C, no ESP-IDF dependency, host-testable exactly like
 * panel_discovery (test/host/test_panel_events.c).
 */

#include <stdbool.h>
#include <stdint.h>

#include "ats_datetime.h"
#include "ats_frame.h"
#include "ats_panel_transport.h"
#include "panel_cmd.h"
#include "panel_model.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    ats_datetime_t timestamp;
    uint16_t       code;      /* DATA1, or 0xFF00|DATA2 if escaped */
    uint8_t        params[7]; /* DATA2..DATA8, shifted by one if escaped */
    bool           is_live;   /* false = backlog: decoded and modeled in the log, never surfaced as a change */
    /* true for the three synthetic control-PIN codes 
     * (event_vocab.c's own "device-origin" comment) -- always false for
     * anything ats_panel_events_decode_frame() produces (zero-inited by its
     * memset). Drives mqtt_publish.c's ts_source field. */
    bool           device_origin;
    /* Name of the control_auth.h user whose PIN was involved, set only for
     * the control_pin_rejected/control_locked_out/control_area_not_permitted
     * synthetic events above (NULL for bad_pin/locked_out, which never
     * establish an identity; the matched name for not_permitted) and always
     * NULL for a real panel event. Deliberately a SEPARATE field from the
     * params[]-derived user/user_id/user_name the event payload already
     * emits for codes with a user_idx field map entry -- that triple names
     * a PANEL user (the panel's own numbered user table), this one names a
     * bridge-side control_auth.h identity; conflating them would misrepresent
     * an MQTT PIN as a keypad login. mqtt_publish.c emits it as
     * "control_user". */
    const char     *control_user;
} ats_decoded_event_t;

typedef void (*ats_panel_events_cb_t)(void *ctx, const ats_decoded_event_t *ev);

typedef enum {
    ATS_EV_IDLE = 0,
    ATS_EV_PENDING_FETCH, /* armed, settle delay running before the time-read request */
    ATS_EV_WAITING_TIME,  /* time-read request sent, waiting for CMD 0x18's reply */
    ATS_EV_PENDING_ACK,   /* armed, settle delay running before the event ACK */
    ATS_EV_WAITING_ACK,   /* ACK sent, waiting for whatever the panel sends next */
} ats_events_state_t;

typedef struct {
    uint8_t                cmd_type;
    ats_panel_transport_t  transport;
    ats_panel_cmd_t        *cmd;   /* shared single-slot queue, owned by the caller */
    ats_panel_model_t      *model;

    ats_panel_events_cb_t  on_event;
    void                    *on_event_ctx;

    ats_events_state_t     state;
    bool                    pending_send;
    int64_t                 pending_until_ms;

    bool                    time_known;         /* t0 successfully read */
    bool                    time_fetch_given_up; /* 3 attempts failed -- stop asking, stay conservative */
    unsigned                 time_fetch_attempt;  /* 0..2 */
    int64_t                  t0_seconds;          /* ats_datetime_to_seconds() of the panel's clock at connect */

    bool                    backlog_active; /* true until the first TYPE 0x45 */

    bool                    ack_owed;
    uint8_t                 ack_owed_seq;
} ats_panel_events_t;

void ats_panel_events_init(ats_panel_events_t *e, uint8_t cmd_type,
                            const ats_panel_transport_t *transport,
                            ats_panel_cmd_t *cmd, ats_panel_model_t *model,
                            ats_panel_events_cb_t on_event, void *on_event_ctx);

/* Feed one parsed frame received from the panel while READY. Event decoding
 * happens unconditionally (it never needs the transport) regardless of
 * `state` -- only the ACK send is gated on the shared queue being free. */
void ats_panel_events_on_frame(ats_panel_events_t *e, const ats_frame_t *frame, int64_t now_ms);

/* Drives the deferred-send settle delay and arms the next action (a queued
 * ACK always takes priority over the one-shot time read) whenever the
 * shared queue is free and this module has something to do. */
void ats_panel_events_tick(ats_panel_events_t *e, int64_t now_ms);

/* True while this module currently owns the shared queue (ATS_EV_WAITING_*)
 * -- the caller must check this BEFORE calling ats_panel_cmd_check_timeout()
 * each tick and route a timeout here via ats_panel_events_on_timeout()
 * instead of also acting on it itself, since the queue is a single shared
 * slot and only one caller may consume a given timeout. */
static inline bool ats_panel_events_is_waiting(const ats_panel_events_t *e)
{
    return e->state == ATS_EV_WAITING_TIME || e->state == ATS_EV_WAITING_ACK;
}

/* Broader than ats_panel_events_is_waiting(): true from the moment this
 * module ARMS a send (ATS_EV_PENDING_*, settle delay running, queue not
 * yet actually claimed) through to when it's actually done, not just
 * while WAITING_*. the design notes (panel_poll.h) needs this: two
 * *different* modules now share this queue in READY, and
 * ats_panel_cmd_is_busy() alone can't see the "armed but not yet sent"
 * window -- without this check, panel_poll could arm its own send in that
 * window and both would transmit almost together, exactly the "second
 * request before the first is answered" failure this whole design exists
 * to avoid. The caller must not let anything else
 * arm a send while this is true. */
static inline bool ats_panel_events_owns_slot(const ats_panel_events_t *e)
{
    return e->state != ATS_EV_IDLE;
}

/* Call when ats_panel_cmd_check_timeout() returned true AND
 * ats_panel_events_is_waiting() was true beforehand -- i.e. the timed-out
 * request was this module's, not the caller's own (e.g. keepalive). */
void ats_panel_events_on_timeout(ats_panel_events_t *e, int64_t now_ms);

/* Pure decode, exposed for direct unit testing.
 * Does not classify is_live (that needs backlog/t0 state); callers
 * other than tests get a fully classified event from the on_event callback. */
void ats_panel_events_decode_frame(const ats_frame_t *frame, ats_decoded_event_t *out);

#ifdef __cplusplus
}
#endif
