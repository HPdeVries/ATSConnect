#include "passthrough.h"

#include <errno.h>
#include <string.h>

#include "app_config.h"
#include "ats_uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "passthrough_logic.h"

static const char *TAG = "passthrough";

/* No convention in this tree to follow -- a plain, documented port for
 * whatever virtual-COM bridge (com0com/HW VSP3/socat) the installer's
 * PC points at this device. */
#define ATS_PASSTHROUGH_TCP_PORT 10001

/* the session-handover window. Titan authenticates to the panel
 * itself; this is purely about making sure OUR session is provably closed
 * (by never having opened the port while it might still be alive) before a
 * network client gets the link -- see the header comment on
 * ats_passthrough_task() and the module's own top-of-file spec reference. */
#define ATS_PASSTHROUGH_SILENCE_MS (90 * 1000)

/* "no connection for N minutes (60 as a starting point)". A device
 * stuck in passthrough is a deaf alarm system -- this must not be a state a
 * customer can reach and forget. */
#define ATS_PASSTHROUGH_IDLE_REVERT_MS (60 * 60 * 1000)

/* 2s was ~960 B of panel traffic at 4800
 * baud -- nearly twice ATS_UART_RX_BUF_SIZE (512 B, ats_uart.c) -- so a
 * wedged Titan client didn't just stall the pipe, it could silently drop
 * panel bytes mid-transfer. 250 ms is >3x the worst-case LAN write and
 * still comfortably inside the ring (~120 B at 4800 baud). */
#define ATS_PASSTHROUGH_SEND_TIMEOUT_MS 250

/* 2026-08-18, the half-open-client fix -- see
 * ats_passthrough_client_idle_expired()'s header comment for the bug.
 *
 * TCP keepalive is the primary detector: after 30s of silence on the
 * connection, probe every 10s, give up after 3 unanswered probes. A dead
 * peer is therefore gone in ~60s, and recv() reports it as a real error
 * (ETIMEDOUT) rather than the silence it produces today. The numbers are
 * deliberately far more aggressive than any OS default (lwIP's own is 2
 * hours idle) -- this is a single-client service port on a LAN, and a
 * client that has stopped answering is not one we want to keep the port
 * hostage for.
 *
 * The 15-minute inactivity limit is the backstop for the case keepalive
 * cannot see (peer's stack alive, application wedged). Generous on purpose:
 * an installer can sit on a connected-but-idle Titan for a long time
 * legitimately, and cutting them off costs them the handover window on
 * the way back in. */
#define ATS_PASSTHROUGH_KEEPALIVE_IDLE_S  30
#define ATS_PASSTHROUGH_KEEPALIVE_INTVL_S 10
#define ATS_PASSTHROUGH_KEEPALIVE_COUNT   3
#define ATS_PASSTHROUGH_CLIENT_IDLE_MS    (15 * 60 * 1000)

static volatile bool    s_listening;
static volatile int64_t s_silence_deadline_ms;
static volatile int64_t s_idle_deadline_ms;
static volatile int     s_client_fd = -1;
static char             s_peer_ip[16];

/* Last moment traffic moved in EITHER direction on the current client
 * connection. Written by pump_client() (client->panel) on this module's own
 * task and by on_uart_rx() (panel->client) on ats_rx_task; read only by
 * pump_client(). Same non-atomic tolerance as the counters below -- the
 * worst a torn read can do here is move a 15-minute deadline by one loop
 * iteration. Both directions count: a Titan that is only listening to a
 * chatty panel is every bit as alive as one that is sending. */
static volatile int64_t s_client_last_activity_ms;

/* counts only, never payload bytes.
 * Mirrors ats_passthrough_status_t's own stats
 * fields (ats_passthrough_get_status() copies these into it); kept as a
 * separate internal struct rather than reusing the public one directly,
 * since that one also carries live/derived fields (listening, peer_ip) that
 * are not running accumulators. One instance, cumulative for as long as the
 * device stays in passthrough mode -- a mode switch is always a reboot,
 * so there is no "reset" case to design for. Plain (non-atomic)
 * uint32_t increments from two tasks (this module's own task, and
 * on_uart_rx() on ats_rx_task) -- same tolerance this file's own
 * s_client_fd/s_listening/s_*_deadline_ms already have: a torn read on a
 * diagnostics counter is, at worst, one count briefly stale, never a
 * correctness issue. */
typedef struct {
    uint32_t accepts;
    uint32_t disconnects_clean;
    uint32_t disconnects_recv_error;
    uint32_t disconnects_send_error;
    uint32_t disconnects_idle;
    uint32_t send_timeouts;
    uint32_t bytes_panel_to_client;
    uint32_t bytes_client_to_panel;
} ats_passthrough_stats_t;

static ats_passthrough_stats_t s_stats;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* ats_passthrough_send_fn_t adapter, that change(a) -- wraps the real send(2) so
 * passthrough_logic.c's retry loop can be exercised on the host against a
 * fake one instead. */
static int socket_send_fn(void *ctx, const uint8_t *data, size_t len, int *errno_out)
{
    int fd = *(int *)ctx;
    int n = send(fd, data, len, 0);
    if (n < 0) {
        *errno_out = errno;
    }
    return n;
}

/* ats_uart_start_raw()'s callback, fired from ats_rx_task -- the panel-to-
 * client direction. No client connected is the expected steady state most
 * of the time (silence window, between clients); the panel has no reason to
 * transmit unsolicited with no session open on it, but drop defensively
 * rather than assume that. */
static void on_uart_rx(const uint8_t *data, size_t len, void *ctx)
{
    (void)ctx;
    int fd = s_client_fd;
    if (fd < 0) {
        return;
    }
    s_stats.bytes_panel_to_client += (uint32_t)len; /* that change(g): count, never the bytes themselves */

    bool timed_out = false;
    int  send_errno = 0;
    bool ok = ats_passthrough_send_all(socket_send_fn, &fd, data, len, &timed_out, &send_errno); /* that change(a): retries through a short write */
    if (ok) {
        s_client_last_activity_ms = now_ms(); /* panel->client traffic keeps the connection alive too */
        return;
    }

    s_stats.disconnects_send_error++;
    if (timed_out) {
        s_stats.send_timeouts++;
        ESP_LOGW(TAG, "write to Titan client timed out (%dms) -- dropping the connection", ATS_PASSTHROUGH_SEND_TIMEOUT_MS);
    } else {
        ESP_LOGW(TAG, "write to Titan client failed (errno %d) -- dropping the connection", send_errno);
    }

    /* that change(c), second half: re-read the volatile fd after our own send call
     * (which can block up to ATS_PASSTHROUGH_SEND_TIMEOUT_MS) before acting
     * on it -- ats_passthrough_task() may already have torn this exact
     * session down and started a new one while we were blocked. Shutting
     * down `fd_now` in that case would hit a DIFFERENT, possibly already-
     * accepted client's socket -- exactly the O2 bug this rewrite fixes.
     * shutdown(), not close(): this task never owns the fd (the passthrough
     * task's main loop does, and closes it once pump_client() returns) --
     * shutdown() just makes any of ITS still-pending recv()/send() fail
     * cleanly, which is all this callback needs. */
    int fd_now = s_client_fd;
    if (fd_now == fd) {
        shutdown(fd, SHUT_RDWR); /* pump_client()'s recv() loop notices and cleans up */
    }
}

/* the design's idle auto-revert: clear the flag and reboot into normal operation.
 * Loads a fresh copy rather than reaching into main.c's config -- this
 * module has no access to it (and shouldn't; app_main() owns that
 * instance), and a reload-modify-save is cheap and exactly what the web
 * UI's own POST handler does for the same field. */
static void revert_to_normal(const char *why)
{
    ESP_LOGW(TAG, "%s -- reverting to normal operation and rebooting", why);
    ats_config_t cfg;
    ats_config_load(&cfg);
    cfg.passthrough_enabled = false;
    if (!ats_config_save(&cfg)) {
        ESP_LOGE(TAG, "ats_config_save failed while reverting passthrough -- rebooting anyway");
    }
    esp_restart();
}

/* entering passthrough and re-arming between clients: hold the port
 * closed, counting from `now`, so a client cannot connect while the panel
 * might still believe a session (ours, or the previous Titan client's) is
 * open on the line. `skip` is true only
 * between clients, when the caller has already established (via
 * ats_passthrough_should_skip_rearm_window()) that the previous client sent
 * the panel not one byte -- see that function's own header comment for why
 * that means there is nothing left to protect against. The boot-time call
 * always passes false: that wait protects against OUR OWN just-closed
 * session, which no fact about a Titan client can shorten.
 * ats_passthrough_open_now() (that change (e)) can still cut either case
 * short by moving the deadline to now. */
static void wait_silence_window(bool skip)
{
    if (skip) {
        ESP_LOGI(TAG, "previous client sent the panel 0 bytes -- it opened no session there to wait out, "
                      "skipping the %ds handover window",
                 ATS_PASSTHROUGH_SILENCE_MS / 1000);
        s_silence_deadline_ms = now_ms();
        s_listening = false;
        return;
    }
    s_silence_deadline_ms = now_ms() + ATS_PASSTHROUGH_SILENCE_MS;
    s_listening = false;
    ESP_LOGI(TAG, "holding the port closed for %ds (session handover window)",
             ATS_PASSTHROUGH_SILENCE_MS / 1000);
    while (now_ms() < s_silence_deadline_ms) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void ats_passthrough_open_now(void)
{
    ESP_LOGW(TAG, "operator override -- opening the port now, whatever remains of the handover window "
                  "(a session the previous occupant of this port left open on the panel may still be live)");
    s_silence_deadline_ms = now_ms();
}

static int open_listener(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        ESP_LOGE(TAG, "socket() failed: errno %d", errno);
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(ATS_PASSTHROUGH_TCP_PORT);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind() on :%d failed: errno %d", ATS_PASSTHROUGH_TCP_PORT, errno);
        close(fd);
        return -1;
    }
    /* Backlog 1 is a courtesy, not the enforcement mechanism for the design's
     * "single client, refuse a second" -- that comes from the listener being
     * torn down entirely (below) the moment one client is accepted, so a
     * second connection attempt gets a clean RST (nothing listening) rather
     * than an accepted-but-never-served hang. */
    if (listen(fd, 1) != 0) {
        ESP_LOGE(TAG, "listen() failed: errno %d", errno);
        close(fd);
        return -1;
    }
    return fd;
}

/* Everything that must be true of an accepted client socket before a single
 * byte crosses it. Applied here rather than in pump_client() so it is in
 * force for the panel->client direction too -- on_uart_rx() can fire on
 * ats_rx_task the instant s_client_fd is published, without waiting for
 * pump_client() to be scheduled.
 *
 * TCP_NODELAY (2026-08-18): Nagle's algorithm is actively wrong for this
 * pipe. The panel runs at 4800 baud and ats_uart.c's driver raises a
 * UART_DATA event at the RX FIFO threshold, so a reply longer than that
 * threshold reaches on_uart_rx() as two chunks and leaves here as two
 * send() calls. With Nagle on, the second segment is held until the first
 * is ACKed -- and the peer is Windows, whose delayed ACK is up to 200ms.
 * That is a per-reply stall of up to 200ms that appears only on longer
 * replies, which is precisely the "it works, except sometimes" shape.
 * Nothing about this pipe wants coalescing: it is a serial line, the frames
 * are already small, and the far end is timing them.
 *
 * SO_KEEPALIVE: see the constants' own comment above, and
 * ats_passthrough_client_idle_expired() in passthrough_logic.h for the bug.
 * Failures are logged, not fatal -- a socket without keepalive is still a
 * working pipe, and the 15-minute inactivity backstop still applies. */
static void configure_client_socket(int fd)
{
    s_client_last_activity_ms = now_ms(); /* before s_client_fd is published, so on_uart_rx() never races an unset deadline */

    int one = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0) {
        ESP_LOGW(TAG, "TCP_NODELAY failed: errno %d -- relaying anyway, expect added latency on split replies", errno);
    }

    int idle = ATS_PASSTHROUGH_KEEPALIVE_IDLE_S;
    int intvl = ATS_PASSTHROUGH_KEEPALIVE_INTVL_S;
    int cnt = ATS_PASSTHROUGH_KEEPALIVE_COUNT;
    if (setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one)) != 0 ||
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle)) != 0 ||
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl)) != 0 ||
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt)) != 0) {
        ESP_LOGW(TAG, "TCP keepalive setup failed: errno %d -- falling back on the %d-minute inactivity limit alone",
                 errno, ATS_PASSTHROUGH_CLIENT_IDLE_MS / 60000);
    }
}

/* Waits for a client, honouring the idle-revert deadline while it does.
 * Returns the accepted fd, or -1 if `s_idle_deadline_ms` was reached with no
 * connection -- the caller reverts to normal in that case. */
static int accept_with_idle_timeout(int listen_fd)
{
    for (;;) {
        int64_t remaining_ms = s_idle_deadline_ms - now_ms();
        if (remaining_ms <= 0) {
            return -1;
        }

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_fd, &rfds);
        int64_t wait_ms = remaining_ms < 2000 ? remaining_ms : 2000;
        struct timeval tv = { .tv_sec = (time_t)(wait_ms / 1000), .tv_usec = (suseconds_t)((wait_ms % 1000) * 1000) };

        int r = select(listen_fd + 1, &rfds, NULL, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            ESP_LOGW(TAG, "select() failed: errno %d", errno);
            return -1;
        }
        if (r == 0) {
            continue; /* just this round's wait expiring -- loop back to the idle-deadline check */
        }

        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int fd = accept(listen_fd, (struct sockaddr *)&peer, &peer_len);
        if (fd < 0) {
            ESP_LOGW(TAG, "accept() failed: errno %d", errno);
            continue;
        }

        const uint8_t *b = (const uint8_t *)&peer.sin_addr.s_addr; /* network byte order -- b[0] is the first octet regardless of CPU endianness */
        snprintf(s_peer_ip, sizeof(s_peer_ip), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        configure_client_socket(fd);
        ESP_LOGW(TAG, "Titan client connected from %s", s_peer_ip);
        s_stats.accepts++; /* that change(g) */
        s_idle_deadline_ms = now_ms() + ATS_PASSTHROUGH_IDLE_REVERT_MS; /* fresh budget from the last real connection, per the "idle timer restarts" */
        return fd;
    }
}

typedef enum {
    ATS_PASSTHROUGH_DISCONNECT_IDLE,       /* no traffic either way for ATS_PASSTHROUGH_CLIENT_IDLE_MS -- presumed gone */
    ATS_PASSTHROUGH_DISCONNECT_CLEAN,      /* recv() == 0 -- the client closed its end */
    ATS_PASSTHROUGH_DISCONNECT_RECV_ERROR, /* recv() failed for any other reason */
} ats_passthrough_disconnect_reason_t;

/* The client-to-panel direction, plus the recv loop that detects disconnect.
 * ats_uart_write() is reused as-is for the outbound side (already just
 * "write these bytes to the panel", the design's raw byte sink is symmetric).
 * `bytes_out` (that change (d)) is how many bytes this client actually
 * sent the panel across the whole connection -- what
 * ats_passthrough_should_skip_rearm_window() needs after this returns. */
static ats_passthrough_disconnect_reason_t pump_client(int fd, uint32_t *bytes_out)
{
    struct timeval rcv_tv = { .tv_sec = 1, .tv_usec = 0 }; /* just so this loop wakes up periodically -- no per-byte deadline is implied */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));
    struct timeval snd_tv = { .tv_sec = 0, .tv_usec = ATS_PASSTHROUGH_SEND_TIMEOUT_MS * 1000 }; /* a wedged client must not hang on_uart_rx (ats_rx_task) long enough to overrun the UART ring, the design notes O7 */
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));

    uint32_t total = 0;
    uint8_t  buf[256];
    for (;;) {
        int n = recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            total += (uint32_t)n;
            s_stats.bytes_client_to_panel += (uint32_t)n; /* that change(g): count, never the bytes themselves */
            s_client_last_activity_ms = now_ms();
            ats_uart_write(NULL, buf, (size_t)n);
            continue;
        }
        if (n == 0) {
            ESP_LOGW(TAG, "Titan client %s disconnected", s_peer_ip);
            *bytes_out = total;
            return ATS_PASSTHROUGH_DISCONNECT_CLEAN;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            /* SO_RCVTIMEO firing -- not a real error, but not a licence to
             * loop here forever either (2026-08-18): this used to be a bare
             * `continue`, which is how a half-open connection took the
             * single client slot hostage until the bridge was rebooted.
             * Keepalive normally kills such a peer long before this fires;
             * this catches the case where the peer's stack is answering
             * probes but nothing above it ever will. */
            if (ats_passthrough_client_idle_expired(now_ms(), s_client_last_activity_ms,
                                                     ATS_PASSTHROUGH_CLIENT_IDLE_MS)) {
                ESP_LOGW(TAG, "Titan client %s: no traffic either way for %d minute(s) -- presuming it is gone "
                              "and freeing the port",
                         s_peer_ip, ATS_PASSTHROUGH_CLIENT_IDLE_MS / 60000);
                *bytes_out = total;
                return ATS_PASSTHROUGH_DISCONNECT_IDLE;
            }
            continue;
        }
        ESP_LOGW(TAG, "Titan client %s: recv error (errno %d)", s_peer_ip, errno);
        *bytes_out = total;
        return ATS_PASSTHROUGH_DISCONNECT_RECV_ERROR;
    }
}

void ats_passthrough_task(void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "TITAN PASSTHROUGH ACTIVE -- no panel session, no MQTT, no HA, no notifications "
                  "");

    s_idle_deadline_ms = now_ms() + ATS_PASSTHROUGH_IDLE_REVERT_MS;
    ats_uart_start_raw(on_uart_rx, NULL);

    bool     is_boot = true;
    uint32_t prev_client_bytes_to_panel = 0;

    for (;;) {
        /* that change (d): unconditional at boot, skippable on every later
         * iteration -- see wait_silence_window()'s own header comment. */
        bool skip = ats_passthrough_should_skip_rearm_window(is_boot, prev_client_bytes_to_panel);
        wait_silence_window(skip);
        is_boot = false;

        int listen_fd = open_listener();
        if (listen_fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        s_listening = true;
        ESP_LOGI(TAG, "listening for Titan on TCP :%d", ATS_PASSTHROUGH_TCP_PORT);

        int client_fd = accept_with_idle_timeout(listen_fd);
        close(listen_fd);
        s_listening = false;

        if (client_fd < 0) {
            revert_to_normal("no Titan connection within the idle window"); /* does not return */
        }

        s_client_fd = client_fd;
        uint32_t client_bytes_to_panel = 0;
        ats_passthrough_disconnect_reason_t reason = pump_client(client_fd, &client_bytes_to_panel);
        if (reason == ATS_PASSTHROUGH_DISCONNECT_CLEAN) {
            s_stats.disconnects_clean++;
        } else if (reason == ATS_PASSTHROUGH_DISCONNECT_IDLE) {
            s_stats.disconnects_idle++;
        } else {
            s_stats.disconnects_recv_error++;
        }

        /* that change(c), first half: shutdown() before clearing s_client_fd, before
         * close() -- in that order. shutdown() first so any send() still in
         * flight in on_uart_rx() against this exact fd fails cleanly rather
         * than silently landing somewhere else; s_client_fd cleared next so
         * on_uart_rx() stops picking this fd up at all; close() last, since
         * that is the only one of the three that actually frees the
         * descriptor number for lwIP to hand to the next accept().
 * */
        shutdown(client_fd, SHUT_RDWR);
        s_client_fd = -1;
        close(client_fd);
        s_peer_ip[0] = '\0';

        /* that change (f): refresh here too, not only on accept -- a
         * session that ran longer than ATS_PASSTHROUGH_IDLE_REVERT_MS would
         * otherwise leave the very next accept_with_idle_timeout() call
         * starting with an already-expired deadline, reverting to normal
         * operation immediately even though a client was just connected.
         * That is not what the "idle timer restarts" means. */
        s_idle_deadline_ms = now_ms() + ATS_PASSTHROUGH_IDLE_REVERT_MS;

        prev_client_bytes_to_panel = client_bytes_to_panel;
        ESP_LOGI(TAG, "client gone (%u byte(s) to the panel) -- re-checking the %ds handover window before "
                      "the port reopens",
                 (unsigned)client_bytes_to_panel, ATS_PASSTHROUGH_SILENCE_MS / 1000);
    }
}

void ats_passthrough_get_status(ats_passthrough_status_t *out)
{
    memset(out, 0, sizeof(*out));
    int64_t now = now_ms();

    out->listening = s_listening;
    if (!s_listening) {
        int64_t rem = s_silence_deadline_ms - now;
        out->silence_remaining_s = rem > 0 ? (uint32_t)(rem / 1000) : 0;
    }

    out->client_connected = s_client_fd >= 0;
    if (out->client_connected) {
        strlcpy(out->peer_ip, s_peer_ip, sizeof(out->peer_ip));
    }

    int64_t idle_rem = s_idle_deadline_ms - now;
    out->idle_remaining_s = idle_rem > 0 ? (uint32_t)(idle_rem / 1000) : 0;

    out->accepts = s_stats.accepts;
    out->disconnects_clean = s_stats.disconnects_clean;
    out->disconnects_recv_error = s_stats.disconnects_recv_error;
    out->disconnects_send_error = s_stats.disconnects_send_error;
    out->disconnects_idle = s_stats.disconnects_idle;
    out->send_timeouts = s_stats.send_timeouts;
    out->bytes_panel_to_client = s_stats.bytes_panel_to_client;
    out->bytes_client_to_panel = s_stats.bytes_client_to_panel;
}
