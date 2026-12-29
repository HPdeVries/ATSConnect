#pragma once

/* Startup discovery (sequencing, retry-on-empty)
 *  (names/word table) (generic table read)
 * and the design notes (zone/area/word/user record layouts).
 *Reads the panel's own zone, area, word and user tables over the existing
 * CMD 0x25 generic read mechanism and renders real names into `model` --
 * this is what lets the product need almost no manual setup.
 *
 * Read order is WORDS, then ZONES, AREAS, USERS -- not the table's listed
 * order in the spec (zones/areas/words/users), which is just a table of
 * what to read, not a mandated request order (each table is an independent
 * CMD 0x25 read; nothing in the protocol ties them together). Words first
 * means zone/area names can be rendered as their records arrive, instead of
 * needing a separate word-index scratch buffer per zone/area.
 *
 * Runs entirely through the caller-owned single-slot command queue
 * (panel_cmd.h) -- the same one the handshake and keepalive use -- so it
 * obeys the same one-outstanding-request rule. The
 * caller (panel_session, in ATS_PANEL_DISCOVERY) forwards frames and ticks
 * to it and polls ats_panel_discovery_is_done() to know when to move to
 * READY.
 *
 * Portable C, no ESP-IDF dependency, host-testable against synthetic
 * frames exactly like panel_session (test/host/test_panel_discovery.c).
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

/* Word index space: 1..N is the language pack's
 * built-in vocabulary (ats_words.h); CUSTOM_WORD_BASE+slot is a
 * per-installation renamed word, read live from TABLE=0x38. 256 slots is
 * the full range a single record byte can address 
 * ("word indices are ~10-bit... the panel packs as many... slot number"),
 * comfortably above every installation seen so far (9 renamed words on
 * a real panel). */
#define ATS_DISC_CUSTOM_WORD_BASE 899
#define ATS_DISC_MAX_CUSTOM_WORDS 256

typedef enum {
    ATS_DISC_WORDS = 0,
    ATS_DISC_ZONES,
    ATS_DISC_AREAS,
    ATS_DISC_USERS,     /* TABLE=0x17, tried first */
    ATS_DISC_USERS_IUM, /* TABLE=0x1D, fallback if 0x17 is NAK'd */
    ATS_DISC_COMP_OPTS, /* TABLE=0x1E, `computer-connection:record` -- keypad menu 29 */
    ATS_DISC_PRINT_OPTS,/* TABLE=0x40, `printer:record` -- keypad menu 30 */
    ATS_DISC_DONE,
} ats_discovery_phase_t;

typedef struct {
    uint16_t index; /* full index: ATS_DISC_CUSTOM_WORD_BASE + slot */
    char     text[ATS_MODEL_NAME_LEN];
} ats_disc_word_t;

/* A zone or area whose name uses a word this build has no text for. */
#define ATS_DISC_MAX_MISSING 64
typedef struct {
    bool     is_area;
    uint16_t number;
    uint8_t  word_count;
    uint16_t words[4];
} ats_disc_missing_t;

typedef struct {
    uint8_t                cmd_type; /* ats_frame_type_cmd(addr), for building requests */
    ats_panel_transport_t  transport;
    ats_panel_cmd_t        *cmd;     /* shared single-slot queue, owned by the caller */
    ats_panel_model_t      *model;

    ats_discovery_phase_t  phase;
    uint16_t               start;         /* next paging start index within this phase */
    unsigned                phase_records; /* records collected so far this phase attempt */
    unsigned                phase_attempt; /* 0..2: 3 attempts, 20s gap */
    unsigned                req_attempt;   /* 0..2 -- per-request timeout retry */

    bool                    pending_send;
    int64_t                 pending_until_ms;

    bool                    waiting_retry;
    int64_t                 retry_until_ms;

    ats_disc_word_t         custom_words[ATS_DISC_MAX_CUSTOM_WORDS];
    unsigned                 custom_word_count;

    ats_disc_missing_t      missing[ATS_DISC_MAX_MISSING]; /* extra ones are dropped, not fatal */
    unsigned                 missing_count;

    /* Reporting-gate records, read once per session as the last two
     * discovery phases. These decide whether the panel emits ANY live
     * CMD 0x0F event to us at all -- a panel with menu 29.6/29.7 (or 30.1
     * plus 30.2/30.3) on NEE answers every request perfectly and pushes
     * nothing, which is indistinguishable on the wire from a quiet house.
     * Kept raw: the field ORDER is known from the vendor driver
     * (`computer-connection:record`'s dial-alarm/dial-access,
     * `printer:record`'s real-time/alarm/access/outside/timezone/type) but
     * no bit or byte offset within either record is confirmed yet, so
     * nothing here is decoded. `*_len` is 0 when the panel didn't answer
     * or NAK'd the table. */
    uint8_t                 comp_opts[80];  /* TABLE=0x1E, 75 bytes on the ATS3001 */
    uint8_t                 comp_opts_len;
    uint8_t                 print_opts[8];  /* TABLE=0x40, 3 bytes */
    uint8_t                 print_opts_len;

    bool                    done;
} ats_panel_discovery_t;

void ats_panel_discovery_init(ats_panel_discovery_t *d, uint8_t cmd_type,
                               const ats_panel_transport_t *transport,
                               ats_panel_cmd_t *cmd, ats_panel_model_t *model);

/* Begins discovery: arms the first (words table) request. */
void ats_panel_discovery_start(ats_panel_discovery_t *d, int64_t now_ms);

/* Feed one parsed frame received from the panel while discovery is in
 * progress. Anything that isn't this phase's expected reply (including an
 * unsolicited CMD 0x0F event -- backlog handling is a later step) is
 * ignored without disturbing the outstanding request, same rule as
 * panel_session. */
void ats_panel_discovery_on_frame(ats_panel_discovery_t *d, const ats_frame_t *frame, int64_t now_ms);

/* Drives per-request timeout/retry and the empty-table retry gap. */
void ats_panel_discovery_tick(ats_panel_discovery_t *d, int64_t now_ms);

static inline bool ats_panel_discovery_is_done(const ats_panel_discovery_t *d) { return d->done; }

#ifdef __cplusplus
}
#endif
