#pragma once

/* ESP-IDF UART driver + RX task ("ats_uart.c/.h UART
 * driver, RX task, byte-stream framer") and the design notes. Thin glue: owns the real
 * hardware and an ats_framer_t, and is the one place that satisfies the design's
 * "log every frame in hex, both directions, at DEBUG" requirement, since
 * the portable link/ats_framer.c has no logging dependency of its own.
 */

#include <stddef.h>
#include <stdint.h>

#include "ats_frame.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Queue element pushed by the RX task for every well-formed frame. */
typedef struct {
    ats_frame_t frame;
} ats_uart_rx_item_t;

/* Installs the UART driver on the pins from board_config.h, drives the CTS
 * line asserted ("the ATS1801 will not transmit at all
 * unless its CTS input is high"), and starts the `ats_rx` task (priority
 * 12). `resp_type` configures the framer exactly as
 * ats_frame_candidate_len()/ats_frame_parse() expect --
 * ats_frame_type_resp(panel_addr). */
void ats_uart_start(uint8_t resp_type);

/* Reconfigures the already-running framer's resp_type -- for address
 * auto-detect (panel/panel_addr_scan.h): the driver has
 * to be up (and its TX/RX usable) before the scan can run, but the scan
 * itself doesn't know the panel's address yet, so ats_uart_start() is called
 * with a placeholder first. This reinitializes the framer's parse state the
 * same way UART_FIFO_OVF recovery already does, just with a real resp_type
 * once the scan (or a known config) has one. Call from the same task that
 * owns the RX queue's other consumer, before that consumer starts reading
 * long frames -- like ats_framer_init() itself, this is not safe to race
 * against ats_rx_task feeding it bytes concurrently. */
void ats_uart_set_resp_type(uint8_t resp_type);

/* Every received chunk handed to `cb` verbatim, with no framer applied. */
typedef void (*ats_uart_raw_cb_t)(const uint8_t *data, size_t len, void *ctx);

/* Same driver install/CTS drive/`ats_rx` task as ats_uart_start(), but skips
 * the framer entirely and hands every raw chunk to `cb` instead -- Titan
 * passthrough mode, the one case where nothing
 * above this layer should know or care about frame boundaries. Mutually
 * exclusive with ats_uart_start(); call exactly one of the two per boot. */
void ats_uart_start_raw(ats_uart_raw_cb_t cb, void *ctx);

/* Frames received from the panel, one per queue item. The `panel` task
 * consumes this with a timeout and falls back to ats_panel_session_tick()
 * when it expires (no blocking network call, and
 * unsolicited events may arrive at any time). */
QueueHandle_t ats_uart_get_rx_queue(void);

/* Cumulative panel-link health, counts only -- never a payload byte, so this
 * contains no panel data and is compiled in unconditionally rather than behind
 * CONFIG_ATS_DEV_DIAGNOSTICS. That is the whole point: the panel link is the
 * product's main feature, and a marginal RS232 line has to be readable in the
 * field, off a shipped image, without anyone reflashing a diagnostics build
 * first.
 *
 * Added 2026-08-20. A capture of the raw serial stream 
 * ("The stream carries bytes that are not frames") showed runs of 0x00 bytes
 * arriving from the panel that are not frames. They are harmless -- the
 * framer's CRC scan skips them -- but ats_rx_task() handled only UART_DATA
 * and let UART_BREAK / UART_FRAME_ERR / UART_PARITY_ERR fall through its
 * `default:` uncounted, so there was no way to tell a noisy line from real
 * data in a log. These counters close that.
 *
 * All fields are cumulative since boot and saturate rather than wrap (a
 * counter pinned at UINT32_MAX still says "this is happening constantly",
 * which is the only reading that matters at that magnitude).
 *
 * Reading them: `frame_errors` is the interesting one -- a bad stop bit means
 * baud mismatch, marginal wiring, or noise. `parity_errors` should be exactly
 * 0 forever, since the link is 8N1 and parity is not enabled; anything else
 * means the driver is not configured the way this code thinks it is.
 * `breaks` is the line held low, which on RS232 is also what a disconnected
 * or unpowered transmitter can look like. */
typedef struct {
    uint32_t frame_errors;    /* UART_FRAME_ERR */
    uint32_t parity_errors;   /* UART_PARITY_ERR */
    uint32_t breaks;          /* UART_BREAK */
    uint32_t fifo_overflows;  /* UART_FIFO_OVF */
    uint32_t buffer_full;     /* UART_BUFFER_FULL */
    uint32_t crc_errors;      /* framer CRC rejects, cumulative across the
                               * framer re-inits that overflow recovery does
                               * -- ats_framer_t's own `crc_errors` resets
                               * there, this one does not */
    uint32_t rx_queue_drops;  /* a well-formed frame dropped because the RX
                               * queue was full: the panel task is not
                               * draining fast enough */
} ats_uart_link_stats_t;

/* Snapshot of the counters above. Written only by ats_rx_task, read from any
 * task; the same non-atomic tolerance service/passthrough.c documents for its
 * own counters applies -- a torn read on a diagnostics counter is at worst one
 * count briefly stale, never a correctness issue. */
void ats_uart_get_link_stats(ats_uart_link_stats_t *out);

/* Writes bytes to the panel, logs them in hex at DEBUG. Matches
 * ats_panel_transport_t's write signature so it can be handed to
 * ats_panel_session_init() directly. */
void ats_uart_write(void *ctx, const uint8_t *buf, size_t len);

#ifdef __cplusplus
}
#endif
