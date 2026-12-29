#pragma once

/* The byte-stream framer, the single most important
 * correctness requirement in the link layer. Pure C, no ESP-IDF dependency
 * so it can be built and tested on the host (test/host/); main/link/ats_uart.c
 * is the thin ESP-IDF task that owns one of these and feeds it UART bytes.
 *
 * Rules this implements, each cited because each has already cost real
 * debugging time on this project (see the design notes):
 *   - 0x5E occurs freely inside payloads, so scanning for it is a
 *     resynchronisation heuristic, not a delimiter -- only the CRC settles
 *     where a frame starts.
 *   - On a CRC failure, advance exactly ONE byte and rescan. Never discard
 *     the whole candidate (the PoC's defect: a lost byte swallowed the
 *     frame after it).
 *   - A corrupt LEN can claim up to 255 payload bytes; cap the buffer and
 *     drop a byte rather than stalling forever waiting for bytes that will
 *     never come.
 */

#include <stddef.h>
#include <stdint.h>

#include "ats_frame.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 300 bytes: comfortably above the largest possible
 * frame (263 bytes, a long frame with LEN=255 and the SEQ escape) with
 * headroom, while still bounding a corrupt/adversarial LEN. */
#define ATS_FRAMER_BUF_CAP 300

typedef struct ats_framer ats_framer_t;

/* `raw`/`raw_len` is the exact byte span the frame was parsed from (still
 * escaped, as it was on the wire) -- callers that want to log traffic in
 * hex ("log every frame in hex, both directions, at
 * DEBUG") don't need to re-derive it. */
typedef void (*ats_framer_on_frame_t)(void *ctx, const ats_frame_t *frame,
                                       const uint8_t *raw, size_t raw_len);

/* `raw` points at the failed candidate; `candidate_len` is the one frame's
 * worth of bytes that failed CRC (before the one-byte advance), matching
 * this callback's original contract exactly. `buffered_len` (>= candidate_len)
 * is how much the framer actually has sitting in its buffer at this moment,
 * i.e. it includes whatever arrived immediately after the failed candidate
 * but before it got looked at -- deliberately exposed (2026-08-14, chasing a
 * reproducible on-hardware CRC failure on a real CMD 0x0F event whose
 * payload happened to contain a raw 0x5E byte) so a diagnostic logger can
 * show a few bytes of lookahead: is there a valid frame boundary hiding
 * just past what candidate_len decided, which would point at a LEN
 * miscalculation rather than genuine corruption? `raw` is valid for
 * `buffered_len` bytes, not just `candidate_len`. */
typedef void (*ats_framer_on_crc_error_t)(void *ctx, const uint8_t *raw, size_t candidate_len,
                                           size_t buffered_len);

struct ats_framer {
    uint8_t  buf[ATS_FRAMER_BUF_CAP];
    size_t   len;
    uint8_t  resp_type; /* see ats_frame_candidate_len()'s doc comment */

    void *ctx;
    ats_framer_on_frame_t     on_frame;
    ats_framer_on_crc_error_t on_crc_error;

    unsigned frames_ok;
    unsigned crc_errors;
    unsigned bytes_dropped;
};

void ats_framer_init(ats_framer_t *f, uint8_t resp_type, void *ctx,
                      ats_framer_on_frame_t on_frame,
                      ats_framer_on_crc_error_t on_crc_error);

/* Appends `len` bytes and runs the resync/extract loop, invoking on_frame
 * for every well-formed frame found. Safe to call with any chunk size,
 * including one byte at a time -- a serial line does not preserve message
 * boundaries the way UDP does. */
void ats_framer_feed(ats_framer_t *f, const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
