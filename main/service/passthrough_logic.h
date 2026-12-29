#pragma once

/* Titan passthrough's pure decision logic -- the design notes
 *  and that change (d). `passthrough.c` itself is I/O-only (lwIP
 * sockets, no host stub -- its own header comment), so the two rules real
 * hardware bugs turned on -- how a partial/failed socket write is retried,
 * and whether the session-handover window may be skipped -- live here
 * instead, where they can be exercised for real by
 * test/host/test_passthrough_logic.c against a fake sender rather than by
 * stubbing the socket layer.
 *
 * Portable C, no ESP-IDF dependency, host-testable -- <errno.h>'s
 * EAGAIN/EWOULDBLOCK are standard C, not an ESP-IDF-only header.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Same return contract as POSIX send(2): >0 bytes actually written
 * (possibly fewer than `len` asked for -- a short write, which is normal,
 * not an error), or a value <= 0 with `*errno_out` set to the failing
 * errno. `ats_passthrough_send_all()` never inspects the real `errno`
 * global itself -- passing the value explicitly is what keeps this testable
 * without a real socket. */
typedef int (*ats_passthrough_send_fn_t)(void *ctx, const uint8_t *data, size_t len, int *errno_out);

/* retries `send_fn` until all `len` bytes are gone
 * or a real error stops it. A short write is treated as normal and the loop
 * continues from where it left off -- only `send_fn` returning <= 0 ends
 * it. Returns true once every byte is sent.
 *
 * On failure, `*timed_out_out` (never NULL-checked as optional by the
 * caller, but may be passed NULL here) is set true when the failing
 * errno was EAGAIN/EWOULDBLOCK -- the shape a blocking socket's
 * SO_SNDTIMEO produces on expiry (same convention this codebase already
 * uses for SO_RCVTIMEO, passthrough.c's own pump_client()) -- and false
 * for any other errno (a real error: ECONNRESET, EPIPE, ...). `*errno_out`
 * (also nullable) carries the raw value either way, for logging. */
bool ats_passthrough_send_all(ats_passthrough_send_fn_t send_fn, void *ctx, const uint8_t *data, size_t len,
                               bool *timed_out_out, int *errno_out);

/* may the session-handover window
 * be skipped this time? `is_boot` forces false unconditionally -- that
 * window protects against OUR OWN just-closed session, which the panel has
 * no way to know is closed except by the window elapsing, and nothing about
 * a previous Titan client changes that. Between clients, the window exists
 * to let a session the PREVIOUS client may have opened on the panel expire;
 * a client that sent the panel not one byte cannot have opened one, so
 * there is nothing left for the window to protect against. */
bool ats_passthrough_should_skip_rearm_window(bool is_boot, uint32_t bytes_client_sent_to_panel);

/* Has a connected Titan client gone silent long enough to be presumed gone?
 *
 * The bug this closes (2026-08-18): pump_client()'s recv() loop treated
 * every SO_RCVTIMEO expiry as "not a real error" and looped forever, with
 * no deadline of any kind. A half-open connection -- the installer's laptop
 * suspended, WiFi dropped, cable pulled -- therefore never produced recv()
 * == 0 and never produced an error either, so it held the single client
 * slot indefinitely. the design's idle auto-revert could not help: that deadline
 * is only ever consulted by accept_with_idle_timeout(), which is not
 * running while a client is connected. The only way out was a reboot of the
 * bridge, which is exactly what an intermittent "Titan will not connect"
 * complaint looks like from the outside.
 *
 * TCP keepalive (passthrough.c's own SO_KEEPALIVE block) is the primary
 * detector and much the faster one, because it can tell a dead peer from a
 * merely idle one. This is the backstop for what keepalive structurally
 * cannot see: a peer whose TCP stack is alive and answering probes while
 * the application above it is wedged. Hence a limit generous enough that a
 * human staring at a Titan screen is never cut off by it.
 *
 * `idle_limit_ms <= 0` disables the check entirely (always false). Elapsed
 * time is computed as a signed difference and a negative one reads as "no
 * time has passed", so a caller whose clock somehow runs backwards fails
 * safe (client kept) rather than dropping a live session. */
bool ats_passthrough_client_idle_expired(int64_t now_ms, int64_t last_activity_ms, int64_t idle_limit_ms);

#ifdef __cplusplus
}
#endif
