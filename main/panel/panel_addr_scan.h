#pragma once

/* Panel address auto-detect, decided 2026-08-13,
 * implemented 2026-08-15. Basic (RS232) framing
 * carries only 2 address bits in TYPE, so valid addresses are 0-3; a wrong
 * address makes the panel silently ignore every frame -- indistinguishable
 * from a wrong password or a dead cable. This module tries a login at each
 * address in turn and adopts the first one that ACKs:
 *
 *   for addr in 0,1,2,3:
 *       send wake-up, then login at addr
 *       if a short ACK (TYPE 0x41) arrives within ATS_ADDR_SCAN_TIMEOUT_MS: adopt, done
 *
 * One attempt per address, no retries -- confirmed safe on a real panel:
 * a failed login draws no reply, is not rate-limited,
 * and does not lock the session out (the correct password worked immediately
 * after two wrong attempts). Full scan is ~8s worst case.
 *
 * The short ACK's TYPE (0x41) is fixed regardless of address 
 * (short-frame TYPEs are not built through the address-packing
 * function), so unlike panel_session this module does not need the UART
 * framer configured with the address under test -- whatever resp_type the
 * caller's framer was started with, a login ACK from ANY address decodes
 * correctly as a short frame, because 0x41 can never equal a valid resp_type
 * (those are always (addr&3)<<6, i.e. 0x00/0x40/0x80/0xC0). The caller must
 * still reconfigure the framer to the DETECTED address's resp_type before
 * starting the real session, since long frames (discovery, events, ...) are
 * address-encoded -- see ats_uart_set_resp_type().
 *
 * Portable C, no ESP-IDF dependency, host-testable exactly like the other
 * panel/ modules (test/host/test_panel_addr_scan.c). Reuses panel_cmd.h for
 * the single-outstanding-request timeout/claim bookkeeping but owns its own
 * instance -- this runs before panel_session exists, so there is nothing to
 * share it with.
 */

#include <stdbool.h>
#include <stdint.h>

#include "ats_frame.h"
#include "ats_panel_transport.h"
#include "panel_cmd.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ATS_ADDR_SCAN_IDLE = 0,
    ATS_ADDR_SCAN_WAKEUP, /* wake-up sent, settling before login */
    ATS_ADDR_SCAN_LOGIN,  /* login sent, waiting for ACK or timeout */
    ATS_ADDR_SCAN_DONE,   /* found an address, or exhausted 0-3 */
} ats_addr_scan_state_t;

typedef struct {
    ats_panel_transport_t transport;
    ats_panel_cmd_t        cmd;
    uint8_t                 password_bcd[5];

    ats_addr_scan_state_t  state;
    uint8_t                 addr; /* address currently under test, 0-3 */

    int64_t                 pending_until_ms; /* wakeup -> login settle deadline */

    bool                     found;
    uint8_t                  found_addr;
} ats_addr_scan_t;

/* Fills `s` and leaves it in ATS_ADDR_SCAN_IDLE. Returns false if
 * `password10` is not exactly 10 ASCII digits. */
bool ats_addr_scan_init(ats_addr_scan_t *s, const ats_panel_transport_t *transport,
                         const char *password10);

/* Begins the scan at address 0: sends the wake-up burst. Safe to call again
 * from ATS_ADDR_SCAN_IDLE only. */
void ats_addr_scan_start(ats_addr_scan_t *s, int64_t now_ms);

/* Feed one parsed frame received from the panel. Only meaningful while a
 * login is outstanding (ATS_ADDR_SCAN_LOGIN); ignored otherwise. */
void ats_addr_scan_on_frame(ats_addr_scan_t *s, const ats_frame_t *frame, int64_t now_ms);

/* Drives the wakeup->login settle delay and the per-address login timeout.
 * Call whenever no frame arrived before the next thing that might be due. */
void ats_addr_scan_tick(ats_addr_scan_t *s, int64_t now_ms);

static inline ats_addr_scan_state_t ats_addr_scan_get_state(const ats_addr_scan_t *s) { return s->state; }
static inline bool ats_addr_scan_is_done(const ats_addr_scan_t *s) { return s->state == ATS_ADDR_SCAN_DONE; }

/* Valid once ats_addr_scan_is_done() is true. Returns true and fills
 * *out_addr if an address ACKed; false (out_addr untouched) if all of 0-3
 * were tried with no reply. */
bool ats_addr_scan_result(const ats_addr_scan_t *s, uint8_t *out_addr);

#ifdef __cplusplus
}
#endif
