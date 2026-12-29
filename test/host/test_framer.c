/* Byte-stream framer coverage: split frames, single-byte corruption with a
 * one-byte resync (never discarding the whole candidate), the SEQ==0x5E
 * escape end to end, and the buffer-cap drop path.
 *
 * A framer instance only ever parses bytes flowing in ONE direction -- a
 * client's RX framer (resp_type = ats_frame_type_resp(addr)) only ever sees
 * panel -> client bytes, never the frames the client itself transmits, and
 * vice versa for a mock panel parsing client -> panel bytes. The two
 * directions are tested with separate streams and separate resp_types
 * below, both taken verbatim from the design notes (panel
 * address 1, basic/RS232 framing). */

#include <string.h>

#include "ats_crc.h"
#include "ats_frame.h"
#include "ats_framer.h"
#include "test_util.h"

#define ADDR 1

typedef struct {
    ats_frame_t frames[16];
    size_t      frame_count;
    unsigned    crc_error_count;
} capture_t;

static void on_frame(void *ctx, const ats_frame_t *frame, const uint8_t *raw, size_t raw_len)
{
    (void)raw;
    (void)raw_len;
    capture_t *c = (capture_t *)ctx;
    if (c->frame_count < 16) {
        c->frames[c->frame_count++] = *frame;
    }
}

static void on_crc_error(void *ctx, const uint8_t *raw, size_t candidate_len, size_t buffered_len)
{
    (void)raw;
    (void)candidate_len;
    (void)buffered_len;
    capture_t *c = (capture_t *)ctx;
    c->crc_error_count++;
}

/* What the CLIENT receives during the handshake + one keepalive cycle:
 * login ACK, node-type ACK, node-type response, version response,
 * keepalive ACK. Parsed with resp_type = ats_frame_type_resp(1) = 0x40. */
static const uint8_t kClientRxStream[] = {
    0x5E, 0x41, 0x00, 0x31, 0xE0,                                           /* login ACK */
    0x5E, 0x41, 0x00, 0x31, 0xE0,                                           /* node-type ACK */
    0x5E, 0x40, 0x00, 0x7A, 0x05, 0x20, 0x00, 0x00, 0x00, 0x40, 0x60, 0x96, /* node-type resp */
    0x5E, 0x40, 0x00, 0x24, 0x0D, 0x20, 0x33, 0x30, 0x30, 0x31,
    0x2E, 0x30, 0x34, 0x30, 0x37, 0x2E, 0x31, 0x30, 0x78, 0x26,             /* version resp */
    0x5E, 0x41, 0x00, 0x31, 0xE0,                                           /* keepalive ACK */
};

/* What the PANEL (or a mock standing in for it) receives from the client
 * over the same exchange: login, node-type request, version request,
 * keepalive. Parsed with resp_type = ats_frame_type_cmd(1) = 0x60. */
static const uint8_t kPanelRxStream[] = {
    0x5E, 0x60, 0x00, 0x01, 0x06, 0x01, 0x10, 0x32, 0x54, 0x76, 0x98, 0x7C, 0xC5, /* login */
    0x5E, 0x60, 0x00, 0x7A, 0x00, 0x3D, 0x44,                                     /* node-type req */
    0x5E, 0x60, 0x00, 0x23, 0x00, 0x07, 0x14,                                     /* version req */
    0x5E, 0x64, 0x00, 0x2B, 0x70,                                                 /* keepalive */
};

static void test_client_rx_whole_stream_at_once(void)
{
    capture_t cap = { 0 };
    ats_framer_t f;
    ats_framer_init(&f, ats_frame_type_resp(ADDR), &cap, on_frame, on_crc_error);

    ats_framer_feed(&f, kClientRxStream, sizeof(kClientRxStream));

    EXPECT_EQ_U(cap.frame_count, 5);
    EXPECT_EQ_U(cap.crc_error_count, 0);
    EXPECT_EQ_U(f.frames_ok, 5);

    EXPECT(!cap.frames[0].is_long);
    EXPECT_EQ_U(cap.frames[0].type, ATS_TYPE_ACK); /* login ACK */
    EXPECT(!cap.frames[1].is_long);                 /* node-type ACK */
    EXPECT(cap.frames[2].is_long);
    EXPECT_EQ_U(cap.frames[2].cmd, 0x7A);            /* node-type resp */
    EXPECT(cap.frames[3].is_long);
    EXPECT_EQ_U(cap.frames[3].cmd, 0x24);            /* version resp */
    EXPECT(!cap.frames[4].is_long);                  /* keepalive ACK */
}

static void test_panel_rx_whole_stream_at_once(void)
{
    capture_t cap = { 0 };
    ats_framer_t f;
    ats_framer_init(&f, ats_frame_type_cmd(ADDR), &cap, on_frame, on_crc_error);

    ats_framer_feed(&f, kPanelRxStream, sizeof(kPanelRxStream));

    EXPECT_EQ_U(cap.frame_count, 4);
    EXPECT_EQ_U(cap.crc_error_count, 0);

    EXPECT(cap.frames[0].is_long);
    EXPECT_EQ_U(cap.frames[0].cmd, 0x01); /* login */
    EXPECT_EQ_U(cap.frames[0].len, 6);
    EXPECT(cap.frames[1].is_long);
    EXPECT_EQ_U(cap.frames[1].cmd, 0x7A); /* node-type req */
    EXPECT(cap.frames[2].is_long);
    EXPECT_EQ_U(cap.frames[2].cmd, 0x23); /* version req */
    EXPECT(!cap.frames[3].is_long);
    EXPECT_EQ_U(cap.frames[3].type, ATS_TYPE_KEEPALIVE);
}

static void test_one_byte_at_a_time(void)
{
    /* A serial line delivers bytes with no boundary at all -- feed the same
     * stream one byte per call and confirm the result is identical. */
    capture_t cap = { 0 };
    ats_framer_t f;
    ats_framer_init(&f, ats_frame_type_resp(ADDR), &cap, on_frame, on_crc_error);

    for (size_t i = 0; i < sizeof(kClientRxStream); i++) {
        ats_framer_feed(&f, &kClientRxStream[i], 1);
    }

    EXPECT_EQ_U(cap.frame_count, 5);
    EXPECT_EQ_U(cap.crc_error_count, 0);
}

static void test_split_across_arbitrary_chunks(void)
{
    /* Split at a few arbitrary points, including mid-frame. */
    capture_t cap = { 0 };
    ats_framer_t f;
    ats_framer_init(&f, ats_frame_type_resp(ADDR), &cap, on_frame, on_crc_error);

    size_t splits[] = { 3, 7, 1, 20, 15, 2 };
    size_t pos = 0;
    for (size_t i = 0; i < sizeof(splits) / sizeof(splits[0]) && pos < sizeof(kClientRxStream); i++) {
        size_t take = splits[i];
        if (pos + take > sizeof(kClientRxStream)) {
            take = sizeof(kClientRxStream) - pos;
        }
        ats_framer_feed(&f, &kClientRxStream[pos], take);
        pos += take;
    }
    if (pos < sizeof(kClientRxStream)) {
        ats_framer_feed(&f, &kClientRxStream[pos], sizeof(kClientRxStream) - pos);
    }

    EXPECT_EQ_U(cap.frame_count, 5);
    EXPECT_EQ_U(cap.crc_error_count, 0);
}

static void test_corruption_resyncs_one_byte_at_a_time(void)
{
    /* Flip the last CRC byte of the login ACK so it fails, then append an
     * intact node-type ACK right after. The framer must report exactly one
     * CRC error, drop exactly one byte at a time to resync (not discard the
     * whole 5-byte candidate at once), and still recover the following
     * frame -- the PoC's defect this replaces (the design notes)
 * . */
    uint8_t stream[] = {
        0x5E, 0x41, 0x00, 0x31, 0xE1, /* login ACK, last CRC byte flipped: E0 -> E1 */
        0x5E, 0x41, 0x00, 0x31, 0xE0, /* node-type ACK, intact */
    };

    capture_t cap = { 0 };
    ats_framer_t f;
    ats_framer_init(&f, ats_frame_type_resp(ADDR), &cap, on_frame, on_crc_error);

    ats_framer_feed(&f, stream, sizeof(stream));

    EXPECT_EQ_U(cap.crc_error_count, 1);
    EXPECT_EQ_U(cap.frame_count, 1);
    EXPECT(!cap.frames[0].is_long);
    EXPECT_EQ_U(cap.frames[0].type, ATS_TYPE_ACK);
    /* One byte dropped for the failed CRC candidate itself, then one more
     * per non-sync byte scanned past (0x41 0x00 0x31 0xE1) before the next
     * 0x5E is found: 1 + 4 = 5. */
    EXPECT_EQ_U(f.bytes_dropped, 5);
}

static void test_stray_5e_inside_stream_does_not_lose_next_frame(void)
{
    /* A bare 0x5E with nothing following it (e.g. a wake-up byte arriving
     * interleaved, or line noise) must not desynchronise the next real
     * frame. */
    uint8_t stream[] = {
        0x5E, /* stray sync byte, no frame follows it */
        0x5E, 0x41, 0x00, 0x31, 0xE0, /* real login ACK right after */
    };

    capture_t cap = { 0 };
    ats_framer_t f;
    ats_framer_init(&f, ats_frame_type_resp(ADDR), &cap, on_frame, on_crc_error);

    ats_framer_feed(&f, stream, sizeof(stream));

    EXPECT_EQ_U(cap.frame_count, 1);
    EXPECT(!cap.frames[0].is_long);
    EXPECT_EQ_U(cap.frames[0].type, ATS_TYPE_ACK);
}

static void test_seq_5e_escape_through_framer(void)
{
    /* the design's own worked example, byte for byte (a panel ->
     * client frame, so it belongs on the client-RX resp_type). */
    uint8_t stream[] = {
        0x5E, 0x40, 0x5E, 0xFF, 0x87, 0x04, 0xC0, 0x00, 0xDF, 0x00, 0xEE, 0x2F,
    };
    /* CRC recomputed for TYPE=0x40 below rather than reusing the design's
     * TYPE=0x40 panel-reply example verbatim, so the trailing bytes here
     * are illustrative-but-self-consistent, not a second capture -- the
     * escape mechanics are what this test exercises. */
    uint8_t unescaped[] = { 0x40, 0x5E, 0x87, 0x04, 0xC0, 0x00, 0xDF, 0x00 };
    uint16_t crc = ats_crc16_modbus(unescaped, sizeof(unescaped));
    stream[10] = (uint8_t)(crc & 0xFF);
    stream[11] = (uint8_t)((crc >> 8) & 0xFF);

    capture_t cap = { 0 };
    ats_framer_t f;
    ats_framer_init(&f, ats_frame_type_resp(ADDR), &cap, on_frame, on_crc_error);

    ats_framer_feed(&f, stream, sizeof(stream));

    EXPECT_EQ_U(cap.crc_error_count, 0);
    EXPECT_EQ_U(cap.frame_count, 1);
    EXPECT(cap.frames[0].is_long);
    EXPECT_EQ_U(cap.frames[0].seq, 0x5E);
    EXPECT_EQ_U(cap.frames[0].cmd, 0x87);
    EXPECT_EQ_U(cap.frames[0].len, 4);
    uint8_t expect_payload[] = { 0xC0, 0x00, 0xDF, 0x00 };
    EXPECT_EQ_BYTES(cap.frames[0].payload, expect_payload, 4);
}

/* The live event that proved the escape is not SEQ-only, fed through the
 * framer exactly as the UART delivers it, followed by a normal ACK -- the
 * bug wedged the stream, so "the next frame still arrives" is the part that
 * actually matters. See test_frame.c's own regression test for the byte
 * derivation. */
static void test_payload_5e_escape_through_framer(void)
{
    uint8_t stream[] = {
        0x5E, 0x40, 0x00, 0x0F, 0x0C,
        0x0E, 0x49, 0xA1, 0x5E, 0xFF,
        0xFF, 0x49, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x73, 0xAD,
        0x5E, 0x41, 0x00, 0x31, 0xE0, /* the ACK that used to never be reached */
    };

    capture_t cap = { 0 };
    ats_framer_t f;
    ats_framer_init(&f, ats_frame_type_resp(ADDR), &cap, on_frame, on_crc_error);
    ats_framer_feed(&f, stream, sizeof(stream));

    EXPECT_EQ_U(cap.crc_error_count, 0);
    EXPECT_EQ_U(cap.frame_count, 2);
    EXPECT_EQ_U(cap.frames[0].cmd, 0x0F);
    EXPECT_EQ_U(cap.frames[0].len, 0x0C);
    EXPECT_EQ_U(cap.frames[0].payload[3], 0x5E); /* the TIME byte, un-stuffed */
    EXPECT_EQ_U(cap.frames[0].payload[4], 0xFF); /* DATA1, not the escape marker */
    EXPECT_EQ_U(cap.frames[1].type, ATS_TYPE_ACK);

    /* Same bytes arriving one at a time must give the identical result --
     * the scan now returns NEED_MORE repeatedly where the old arithmetic
     * answered from the header alone. */
    capture_t cap2 = { 0 };
    ats_framer_init(&f, ats_frame_type_resp(ADDR), &cap2, on_frame, on_crc_error);
    for (size_t i = 0; i < sizeof(stream); i++) {
        ats_framer_feed(&f, &stream[i], 1);
    }
    EXPECT_EQ_U(cap2.crc_error_count, 0);
    EXPECT_EQ_U(cap2.frame_count, 2);
}

/* A frame whose LAST byte is 0x5E is stuffed on transmit, but the receiver
 * deliberately does not look one byte past the frame to un-stuff it (that
 * would stall a complete frame until the panel happened to send again).
 * The stray 0xFF is left for the framer's ordinary non-sync-byte skip, so
 * what must hold is that it costs one dropped byte and nothing else --
 * above all, the following frame still parses. */
static void test_trailing_5e_stuffing_costs_one_dropped_byte(void)
{
    uint8_t out[ATS_MAX_FRAME_LEN];
    uint8_t payload[] = { 0x06 }; /* chosen so the CRC high byte lands on 0x5E */
    size_t n = ats_frame_build_long(ats_frame_type_resp(ADDR), 0x00, 0x0F,
                                     payload, sizeof(payload), out, sizeof(out));
    EXPECT_EQ_U(n, 5 + 1 + 2 + 1); /* the trailing 0x5E is stuffed */
    EXPECT_EQ_U(out[n - 2], 0x5E);
    EXPECT_EQ_U(out[n - 1], ATS_ESCAPE_BYTE);

    uint8_t stream[ATS_MAX_FRAME_LEN + 5];
    memcpy(stream, out, n);
    uint8_t ack[] = { 0x5E, 0x41, 0x00, 0x31, 0xE0 };
    memcpy(stream + n, ack, sizeof(ack));

    capture_t cap = { 0 };
    ats_framer_t f;
    ats_framer_init(&f, ats_frame_type_resp(ADDR), &cap, on_frame, on_crc_error);
    ats_framer_feed(&f, stream, n + sizeof(ack));

    EXPECT_EQ_U(cap.crc_error_count, 0);
    EXPECT_EQ_U(cap.frame_count, 2);
    EXPECT_EQ_U(cap.frames[0].cmd, 0x0F);
    EXPECT_EQ_U(cap.frames[1].type, ATS_TYPE_ACK);
    EXPECT_EQ_U(f.bytes_dropped, 1); /* exactly the stray escape byte */
}

static void test_buffer_cap_drops_rather_than_stalls(void)
{
    /* A long-frame header claiming the maximum possible LEN (255), followed
     * by garbage that is never a valid continuation of it, must not wedge
     * the framer forever: whether it resyncs via the CRC-failure path once
     * enough bytes have arrived to attempt a parse, or via the explicit
     * cap-triggered drop while still short of the claimed length, buffered
     * bytes must never sit pinned at the cap with no progress. Feed a real
     * frame afterwards and confirm it still gets found. */
    capture_t cap = { 0 };
    ats_framer_t f;
    ats_framer_init(&f, ats_frame_type_resp(ADDR), &cap, on_frame, on_crc_error);

    uint8_t bogus_header[] = { 0x5E, 0x40, 0x00, 0x7A, 0xFF }; /* claims LEN=255, needs 5+255+2=262 bytes total */
    ats_framer_feed(&f, bogus_header, sizeof(bogus_header));
    uint8_t filler[400];
    memset(filler, 0xAA, sizeof(filler)); /* never another 0x5E */
    ats_framer_feed(&f, filler, sizeof(filler));

    EXPECT(f.len < ATS_FRAMER_BUF_CAP); /* did not get stuck pinned at the cap */
    EXPECT(f.bytes_dropped > 0);

    uint8_t real_ack[] = { 0x5E, 0x41, 0x00, 0x31, 0xE0 };
    ats_framer_feed(&f, real_ack, sizeof(real_ack));
    EXPECT_EQ_U(cap.frame_count, 1);
    EXPECT_EQ_U(cap.frames[0].type, ATS_TYPE_ACK);
}

int main(void)
{
    test_client_rx_whole_stream_at_once();
    test_panel_rx_whole_stream_at_once();
    test_one_byte_at_a_time();
    test_split_across_arbitrary_chunks();
    test_corruption_resyncs_one_byte_at_a_time();
    test_stray_5e_inside_stream_does_not_lose_next_frame();
    test_seq_5e_escape_through_framer();
    test_payload_5e_escape_through_framer();
    test_trailing_5e_stuffing_costs_one_dropped_byte();
    test_buffer_cap_drops_rather_than_stalls();
    return test_summary("test_framer");
}
