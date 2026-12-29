#pragma once

/* Titan passthrough mode -- the design notes. A raw TCP<->UART pipe
 * against the panel's ATS1801 computer port, so an installer's Titan (via a
 * PC-side virtual COM port) can service a panel that has no ATS1806,
 * with no protocol knowledge on this side. Entered by
 * rebooting with app_config.h's `passthrough_enabled` set (a mode
 * switch, not a live suspend) -- main.c's app_main() branches to
 * ats_passthrough_task() instead of the normal panel/MQTT boot when that
 * flag is set, and every other product function (panel session, MQTT, HA,
 * notifications) is simply never started.
 *
 * ESP-IDF only (lwIP sockets, no host stub) -- consistent with web_portal.c,
 * the other raw-socket module in this tree.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Never returns -- run from its own task (main.c's passthrough boot branch).
 * Starts the UART in raw mode (ats_uart_start_raw()) itself; caller must not
 * also call ats_uart_start()/ats_uart_start_raw(). */
void ats_passthrough_task(void *arg);

typedef struct {
    bool     listening;             /* silence window elapsed, port open */
    uint32_t silence_remaining_s;   /* the design's 90s handover window; 0 once listening */
    bool     client_connected;
    char     peer_ip[16];           /* "" if no client */
    uint32_t idle_remaining_s;      /* seconds left before the design's auto-revert fires */

    /* diagnostics, so a Titan session leaves
     * evidence behind instead of "it didn't work" with nothing to go on.
     * Counts only, cumulative since boot into passthrough, NEVER payload
     * bytes and the design notes apply here
     * exactly as everywhere else. */
    uint32_t accepts;
    uint32_t disconnects_clean;      /* client closed its end (recv() == 0) */
    uint32_t disconnects_recv_error; /* recv() failed for any other reason */
    uint32_t disconnects_send_error; /* our send() to the client failed (timeout or a real error) */
    uint32_t disconnects_idle;       /* no traffic either way for the inactivity limit -- a half-open client we freed the port from */
    uint32_t send_timeouts;          /* the send-error subset that was specifically SO_SNDTIMEO expiring */
    uint32_t bytes_panel_to_client;
    uint32_t bytes_client_to_panel;
} ats_passthrough_status_t;

/* For the web dashboard's passthrough page/status JSON (the design notes "say it loudly
 * in the UI"). Safe to call from any task -- the fields it reads are simple
 * ints/flags written only by ats_passthrough_task, and a stale-by-one-second
 * read on a status display is harmless (no correctness path depends on it). */
void ats_passthrough_get_status(ats_passthrough_status_t *out);

/* the passthrough page's operator
 * override ("Open port now"). Cuts short whatever remains of the design notes
 * handover window -- the caller (web_api.c) is responsible for the warning
 * that a session the previous occupant of this port left open on the panel
 * may still be live; this function does exactly what it's told, no
 * judgement of its own. A no-op if the port is already open or no wait is
 * in progress. Safe to call from any task, same as ats_passthrough_get_status(). */
void ats_passthrough_open_now(void);

#ifdef __cplusplus
}
#endif
