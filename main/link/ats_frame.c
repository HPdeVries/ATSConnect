#include "ats_frame.h"

#include <string.h>

#include "ats_crc.h"

size_t ats_frame_build_wakeup(uint8_t *out, size_t out_cap, unsigned count)
{
    if (out_cap < count) {
        return 0;
    }
    memset(out, ATS_SYNC_BYTE, count);
    return count;
}

/* Serializes an already-CRC'd unescaped frame body onto the wire: the sync
 * byte, then every body byte, with a literal 0xFF inserted after each 0x5E.
 * The trailing byte is stuffed too if it is 0x5E --
 * an unstuffed one would look exactly like the start of the next frame to
 * the receiver, which is the whole point of the rule. Returns bytes
 * written, or 0 if out_cap is too small. */
static size_t stuff_frame(const uint8_t *body, size_t n, uint8_t *out, size_t out_cap)
{
    if (out_cap < 1) {
        return 0;
    }
    size_t o = 0;
    out[o++] = ATS_SYNC_BYTE;
    for (size_t i = 0; i < n; i++) {
        if (o + (body[i] == ATS_SYNC_BYTE ? 2u : 1u) > out_cap) {
            return 0;
        }
        out[o++] = body[i];
        if (body[i] == ATS_SYNC_BYTE) {
            out[o++] = ATS_ESCAPE_BYTE;
        }
    }
    return o;
}

/* The inverse: reads `want` unescaped bytes out of a raw frame buffer,
 * starting after the leading sync byte, dropping the 0xFF that follows each
 * 0x5E. Writes them to `out` when non-NULL (NULL = count only, used to size
 * a candidate without needing a buffer), and the number of RAW bytes
 * consumed to *raw_used. Returns false if `avail` runs out first.
 *
 * The escape lookahead is deliberately skipped for the LAST byte produced:
 * after it there is nothing left to mis-frame, and peeking one byte further
 * would otherwise stall a completed frame until the panel happens to send
 * again. If that byte was stuffed, the stray 0xFF simply falls to the
 * framer's non-sync-byte skip on the next pass. */
static bool unstuff(const uint8_t *raw, size_t avail, size_t want, uint8_t *out, size_t *raw_used)
{
    size_t i = 1, o = 0;
    while (o < want) {
        if (i >= avail) {
            return false;
        }
        uint8_t b = raw[i++];
        if (out) {
            out[o] = b;
        }
        o++;
        if (b == ATS_SYNC_BYTE && o < want) {
            if (i >= avail) {
                return false;
            }
            if (raw[i] == ATS_ESCAPE_BYTE) {
                i++;
            }
            /* Not 0xFF: this 0x5E is not a stuffed data byte, so the
             * candidate started in the wrong place. Left alone -- the CRC
             * will fail and the framer resyncs one byte at a time, rather
             * than this silently swallowing a byte it cannot explain. */
        }
    }
    *raw_used = i;
    return true;
}

size_t ats_frame_build_short(uint8_t type, uint8_t seq, uint8_t *out, size_t out_cap)
{
    uint8_t body[4];
    body[0] = type;
    body[1] = seq;
    uint16_t crc = ats_crc16_modbus(body, 2);
    body[2] = (uint8_t)(crc & 0xFF);
    body[3] = (uint8_t)((crc >> 8) & 0xFF);
    return stuff_frame(body, sizeof(body), out, out_cap);
}

size_t ats_frame_build_long(uint8_t type, uint8_t seq, uint8_t cmd,
                             const uint8_t *payload, uint8_t len,
                             uint8_t *out, size_t out_cap)
{
    if (len > 0 && payload == NULL) {
        return 0;
    }

    uint8_t body[ATS_MAX_UNESCAPED_LEN];
    size_t u = 0;
    body[u++] = type;
    body[u++] = seq;
    body[u++] = cmd;
    body[u++] = len;
    if (len > 0) {
        memcpy(&body[u], payload, len);
    }
    u += len;
    uint16_t crc = ats_crc16_modbus(body, u);
    body[u++] = (uint8_t)(crc & 0xFF);
    body[u++] = (uint8_t)((crc >> 8) & 0xFF);

    return stuff_frame(body, u, out, out_cap);
}

ats_frame_len_result_t ats_frame_candidate_len(const uint8_t *buf, size_t avail,
                                                uint8_t resp_type, size_t *out_len)
{
    if (avail < 1) {
        return ATS_FRAME_NEED_MORE;
    }
    if (buf[0] != ATS_SYNC_BYTE) {
        return ATS_FRAME_BAD_SYNC;
    }

    /* TYPE alone decides short vs long, but it may itself be stuffed, so
     * everything goes through unstuff() rather than indexing raw bytes. */
    uint8_t hdr[4];
    size_t used;
    if (!unstuff(buf, avail, 1, hdr, &used)) {
        return ATS_FRAME_NEED_MORE;
    }

    if (hdr[0] != resp_type) {
        /* Short frame: TYPE SEQ CRC_LO CRC_HI. */
        if (!unstuff(buf, avail, 4, hdr, &used)) {
            return ATS_FRAME_NEED_MORE;
        }
        *out_len = used;
        return ATS_FRAME_GOT_LEN;
    }

    /* Long frame: read as far as LEN, then out to the end of the CRC. */
    if (!unstuff(buf, avail, 4, hdr, &used)) {
        return ATS_FRAME_NEED_MORE;
    }
    if (!unstuff(buf, avail, 4 + (size_t)hdr[3] + 2, NULL, &used)) {
        return ATS_FRAME_NEED_MORE;
    }
    *out_len = used;
    return ATS_FRAME_GOT_LEN;
}

bool ats_frame_parse(const uint8_t *buf, size_t frame_len, uint8_t resp_type, ats_frame_t *out)
{
    memset(out, 0, sizeof(*out));

    uint8_t u[ATS_MAX_UNESCAPED_LEN];
    size_t used;
    if (!unstuff(buf, frame_len, 1, u, &used)) {
        return false;
    }
    out->type = u[0];
    out->is_long = (out->type == resp_type);

    /* `body` = the unescaped bytes the CRC covers, which the two trailing
     * CRC bytes then follow. */
    size_t body = 2; /* short frame: TYPE SEQ */
    if (out->is_long) {
        if (!unstuff(buf, frame_len, 4, u, &used)) {
            return false;
        }
        body = 4 + (size_t)u[3]; /* TYPE SEQ CMD LEN + payload */
    }

    if (!unstuff(buf, frame_len, body + 2, u, &used)) {
        return false;
    }
    uint16_t calc = ats_crc16_modbus(u, body);
    uint16_t recv = (uint16_t)u[body] | ((uint16_t)u[body + 1] << 8);
    if (calc != recv) {
        return false;
    }

    out->seq = u[1];
    if (out->is_long) {
        out->cmd = u[2];
        out->len = u[3];
        memcpy(out->payload, &u[4], out->len);
    }
    return true;
}

bool ats_panel_encode_password(const char *digits10, uint8_t out5[5])
{
    size_t n = strlen(digits10);
    if (n != 10) {
        return false;
    }
    for (size_t i = 0; i < 10; i++) {
        if (digits10[i] < '0' || digits10[i] > '9') {
            return false;
        }
    }
    for (size_t i = 0; i < 5; i++) {
        uint8_t d0 = (uint8_t)(digits10[2 * i] - '0');     /* -> low nibble */
        uint8_t d1 = (uint8_t)(digits10[2 * i + 1] - '0'); /* -> high nibble */
        out5[i] = (uint8_t)((d1 << 4) | d0);
    }
    return true;
}
