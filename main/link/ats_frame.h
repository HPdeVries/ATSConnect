#pragma once

/* Frame build/parse and escape handling.
 * Pure C, no ESP-IDF dependency so it can be built and tested on the
 * host (test/host/). Basic (RS232) framing only: no `80 00` extended-address
 * field.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ATS_SYNC_BYTE   0x5E
#define ATS_ESCAPE_BYTE 0xFF

#define ATS_MAX_PAYLOAD 255
/* Unescaped long frame: TYPE SEQ CMD LEN PAYLOAD... CRC_LO CRC_HI */
#define ATS_MAX_UNESCAPED_LEN (4 + ATS_MAX_PAYLOAD + 2)
/* On the wire, worst case: the leading sync byte, then every single byte
 * escaped (byte stuffing doubles a frame of all
 * 0x5E). Real frames carry 0-2 escapes; this is the bound, not a size to
 * expect. */
#define ATS_MAX_FRAME_LEN (1 + 2 * ATS_MAX_UNESCAPED_LEN)

/* Short-frame TYPE values are fixed regardless of panel address 
 * ("a separate, simpler frame kind" not built through the
 * address-packing function). */
#define ATS_TYPE_ACK             0x41
#define ATS_TYPE_KEEPALIVE       0x64
#define ATS_TYPE_EVENT_ACK       0x73
#define ATS_TYPE_BATCH_COMPLETE  0x45
#define ATS_TYPE_CMD_REJECTED    0x43
#define ATS_TYPE_TABLE_NOT_FOUND 0x47

/* Long-frame TYPE values ARE address-encoded.
 * Basic framing only carries 2 address bits, so only addresses
 * 0-3 are representable -- reject anything else in config validation. */
static inline uint8_t ats_frame_type_cmd(uint8_t addr)
{
    return (uint8_t)(((addr & 0x03u) << 6) | 0x20u); /* client -> panel */
}

static inline uint8_t ats_frame_type_resp(uint8_t addr)
{
    return (uint8_t)((addr & 0x03u) << 6); /* panel -> client */
}

typedef struct {
    uint8_t type;
    uint8_t seq;
    bool    is_long;                    /* true for the address's resp/cmd TYPE, false for every fixed short TYPE */
    uint8_t cmd;                        /* valid only if is_long */
    uint8_t len;                        /* valid only if is_long */
    uint8_t payload[ATS_MAX_PAYLOAD];   /* valid only if is_long, first `len` bytes */
} ats_frame_t;

/* --- Building (outgoing) --- */

/* `count` copies of the bare sync byte, no CRC 
 * (the wake-up burst). Returns bytes written, or 0 if out_cap is too small. */
size_t ats_frame_build_wakeup(uint8_t *out, size_t out_cap, unsigned count);

/* Byte stuffing (corrected 2026-08-14): EVERY 0x5E
 * after the leading sync byte -- in TYPE, SEQ, CMD, LEN, the payload or the
 * CRC alike -- is followed by a literal 0xFF on the wire, and the CRC is
 * computed over the UNESCAPED bytes. The rule was previously implemented
 * for SEQ only, which is where it was first observed; a live event whose
 * TIME field contained a 0x5E proved it applies throughout. Both build
 * functions below therefore emit stuffed bytes, and the parse functions
 * un-stuff before doing anything else.
 *
 * Short frame: 5E TYPE SEQ CRC_LO CRC_HI, plus one byte per 0x5E stuffed.
 * Returns bytes written, or 0 if out_cap is too small. */
size_t ats_frame_build_short(uint8_t type, uint8_t seq, uint8_t *out, size_t out_cap);

/* Long frame: 5E TYPE SEQ CMD LEN PAYLOAD... CRC_LO CRC_HI, plus one byte
 * per 0x5E stuffed. `type` must already encode the address
 * (ats_frame_type_cmd()). Returns bytes written, or 0 if out_cap is too
 * small or len > ATS_MAX_PAYLOAD. */
size_t ats_frame_build_long(uint8_t type, uint8_t seq, uint8_t cmd,
                             const uint8_t *payload, uint8_t len,
                             uint8_t *out, size_t out_cap);

/* --- Parsing (incoming) --- */

typedef enum {
    ATS_FRAME_NEED_MORE = 0, /* not enough bytes buffered yet to know the candidate length */
    ATS_FRAME_GOT_LEN,       /* *out_len now holds the total frame length to wait for */
    ATS_FRAME_BAD_SYNC,      /* buf[0] != 0x5E */
} ats_frame_len_result_t;

/* How many RAW (still-stuffed) bytes the frame starting at buf[0] (must be
 * 0x5E) needs in total, given `avail` bytes are currently buffered. Because
 * stuffing makes the wire length depend on the content, this scans rather
 * than computing 5 + LEN + 2, and can return NEED_MORE several times as the
 * frame arrives. `resp_type` is the
 * long-frame TYPE this side of the link expects to receive (the framer's
 * "is this a long frame" test) -- ats_frame_type_resp(addr) for a client
 * receiving from the panel, ats_frame_type_cmd(addr) for a mock panel
 * receiving from a client. */
ats_frame_len_result_t ats_frame_candidate_len(const uint8_t *buf, size_t avail,
                                                uint8_t resp_type, size_t *out_len);

/* Parses exactly `frame_len` raw bytes (as returned by
 * ats_frame_candidate_len) starting at buf[0] == 0x5E. Un-stuffs, then
 * verifies the CRC over the unescaped bytes (the CRC is
 * computed over the UNESCAPED frame). Returns false on CRC mismatch -- the caller
 * must then advance exactly one byte and rescan, never discard the whole
 * candidate. */
bool ats_frame_parse(const uint8_t *buf, size_t frame_len, uint8_t resp_type, ats_frame_t *out);

/* Nibble-swapped BCD encoding of a 10-digit password string.
 * Returns false if `digits10` is not exactly 10 ASCII digits. */
bool ats_panel_encode_password(const char *digits10, uint8_t out5[5]);

#ifdef __cplusplus
}
#endif
