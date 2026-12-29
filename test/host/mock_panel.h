#pragma once

/* Host-side mock panel: "replays the design notes.5". Speaks
 * just enough of the real protocol -- login (with the real silence-on-wrong-
 * password behaviour), node-type, version,
 * post-login UI-control activation, keepalive, on-demand event +
 * batch-complete, a
 * single-page CMD 0x25 table read for zones/areas/words/users,
 *  the CMD 0x25 Mode A register-0x18 read panel_events uses to seed
 * its backlog cutoff, and CMD 0x09/0x60 zone/area
 * status polling -- to drive panel_session through a full handshake,
 * discovery, live events and status polling without real hardware.
 *
 * The table-read fixtures are real captured records (zone 1
 * "Hall Closet", area 1 "Ground Floor", the two custom words they use)
 * plus one synthetic user record -- one record
 * per table, page 1 only. A start index past that single record gets a bare
 * ACK, same as the real panel confirmed live 2026-08-13
 *  -- exercising the genuine-silence/timeout fallback path (as
 * opposed to this normal, fast end-of-table signal) needs a purpose-built
 * harness (test/host/test_panel_discovery.c), not this shared mock. Same
 * idea for the event backlog rule and for zone/area status polling:
 * test/host/test_panel_events.c and test/host/test_panel_poll.c drive
 * those with synthetic frames; this mock only proves the wiring
 * end-to-end -- zone 1 always reads normal/closed, area 1 always reads
 * disarmed, and any zone/area this mock didn't also serve at discovery
 * time (i.e. anything but zone 1 / area 1) is answered as "not programmed"
 * (zones) or not answered at all (areas, mirroring a slot with nothing to
 * report).
 *
 * Not a general protocol simulator: only what the design notes steps 3-4 and 6-8 need.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ats_frame.h"
#include "ats_framer.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MOCK_PANEL_OUT_CAP 512

typedef struct {
    uint8_t      addr;
    uint8_t      expect_password[5]; /* nibble-swapped BCD, from ats_panel_encode_password() */
    bool         silent;             /* simulate a dead/unreachable panel: swallow everything */

    ats_framer_t rx;                 /* parses client -> panel bytes (resp_type = ats_frame_type_cmd(addr)) */

    uint8_t      out[MOCK_PANEL_OUT_CAP];
    size_t       out_len;

    unsigned     login_ok_count;
    unsigned     login_rejected_count; /* wrong password or wrong address */
    unsigned     ui_control_count;      /* exact CMD 0x91 / 81 00 FE writes accepted */
    unsigned     ui_control_silent_attempts; /* swallow this many valid writes before ACKing */
    unsigned     node_type_count;
    unsigned     version_count;
    unsigned     event_ack_count;
    unsigned     short_event_poll_count; /* forbidden TYPE 0x23 in normal ATS Connect mode */
    unsigned     titan_event_ack_count;  /* forbidden/unused TYPE 0x33 */

    uint8_t      command_log[32];        /* long CMD values in arrival order */
    unsigned     command_log_count;
} mock_panel_t;

/* `password_digits10` must be exactly 10 ASCII digits. */
void mock_panel_init(mock_panel_t *m, uint8_t addr, const char *password_digits10);

/* Simulate a dead/unreachable panel: every subsequent mock_panel_feed()
 * produces no output at all, regardless of what's sent. */
void mock_panel_set_silent(mock_panel_t *m, bool silent);

/* Swallow the next `attempts` otherwise-valid UI-control writes. Used to
 * prove the session's 2s/3-attempt retry and backoff behaviour. */
void mock_panel_set_ui_control_silent_attempts(mock_panel_t *m, unsigned attempts);

/* Feed bytes the client sent (client -> panel). Replies, if any, accumulate
 * in the internal output buffer -- drain with mock_panel_take_output(). */
void mock_panel_feed(mock_panel_t *m, const uint8_t *data, size_t len);

/* Copies out and clears whatever reply bytes have accumulated. Returns the
 * number of bytes copied (truncated to out_cap; grow MOCK_PANEL_OUT_CAP if
 * that ever actually truncates in a test). */
size_t mock_panel_take_output(mock_panel_t *m, uint8_t *out, size_t out_cap);

/* Appends an unsolicited event frame to the output
 * buffer, using the exact payload from the design notes: DATE
 * 0xC90C / TIME 0x6DBD, DATA1=0x0B area-armed, resulting mask 0x0002, area
 * 2. `seq` is the frame's own SEQ (independent of any client request --
 * events are unsolicited). */
void mock_panel_push_event(mock_panel_t *m, uint8_t seq);

/* Appends a short "batch complete" frame (TYPE 0x45). */
void mock_panel_push_batch_complete(mock_panel_t *m, uint8_t seq);

#ifdef __cplusplus
}
#endif
