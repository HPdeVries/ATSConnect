/* ats_frame build/parse round trips, checked against the literal captured
 * bytes in the design notes (panel address 1, basic/RS232
 * framing), plus the SEQ==0x5E escape. */

#include <string.h>

#include "ats_frame.h"
#include "test_util.h"

#define ADDR 1

static void test_build_matches_capture(void)
{
    uint8_t out[ATS_MAX_FRAME_LEN];

    /* login: 5E 60 00 01 06 01 10 32 54 76 98 7C C5 */
    uint8_t login_payload[] = { 0x01, 0x10, 0x32, 0x54, 0x76, 0x98 };
    uint8_t login_expect[]  = { 0x5E, 0x60, 0x00, 0x01, 0x06, 0x01, 0x10, 0x32, 0x54, 0x76, 0x98, 0x7C, 0xC5 };
    size_t n = ats_frame_build_long(ats_frame_type_cmd(ADDR), 0x00, 0x01,
                                     login_payload, sizeof(login_payload), out, sizeof(out));
    EXPECT_EQ_U(n, sizeof(login_expect));
    EXPECT_EQ_BYTES(out, login_expect, sizeof(login_expect));

    /* login ACK: 5E 41 00 31 E0 */
    uint8_t ack_expect[] = { 0x5E, 0x41, 0x00, 0x31, 0xE0 };
    n = ats_frame_build_short(ATS_TYPE_ACK, 0x00, out, sizeof(out));
    EXPECT_EQ_U(n, sizeof(ack_expect));
    EXPECT_EQ_BYTES(out, ack_expect, sizeof(ack_expect));

    /* node-type request: 5E 60 00 7A 00 3D 44 */
    uint8_t node_req_expect[] = { 0x5E, 0x60, 0x00, 0x7A, 0x00, 0x3D, 0x44 };
    n = ats_frame_build_long(ats_frame_type_cmd(ADDR), 0x00, 0x7A, NULL, 0, out, sizeof(out));
    EXPECT_EQ_U(n, sizeof(node_req_expect));
    EXPECT_EQ_BYTES(out, node_req_expect, sizeof(node_req_expect));

    /* keepalive: 5E 64 00 2B 70 */
    uint8_t ka_expect[] = { 0x5E, 0x64, 0x00, 0x2B, 0x70 };
    n = ats_frame_build_short(ATS_TYPE_KEEPALIVE, 0x00, out, sizeof(out));
    EXPECT_EQ_U(n, sizeof(ka_expect));
    EXPECT_EQ_BYTES(out, ka_expect, sizeof(ka_expect));

    /* event ACK: 5E 73 00 24 80 */
    uint8_t eack_expect[] = { 0x5E, 0x73, 0x00, 0x24, 0x80 };
    n = ats_frame_build_short(ATS_TYPE_EVENT_ACK, 0x00, out, sizeof(out));
    EXPECT_EQ_U(n, sizeof(eack_expect));
    EXPECT_EQ_BYTES(out, eack_expect, sizeof(eack_expect));

    /* too-small output buffer must fail cleanly, not overflow */
    n = ats_frame_build_long(ats_frame_type_cmd(ADDR), 0x00, 0x01,
                              login_payload, sizeof(login_payload), out, 4);
    EXPECT_EQ_U(n, 0);
}

static void test_parse_matches_capture(void)
{
    uint8_t resp_type = ats_frame_type_resp(ADDR);

    /* node-type response: 5E 40 00 7A 05 20 00 00 00 40 60 96 */
    uint8_t node_resp[] = { 0x5E, 0x40, 0x00, 0x7A, 0x05, 0x20, 0x00, 0x00, 0x00, 0x40, 0x60, 0x96 };
    ats_frame_t f;
    bool ok = ats_frame_parse(node_resp, sizeof(node_resp), resp_type, &f);
    EXPECT(ok);
    EXPECT(f.is_long);
    EXPECT_EQ_U(f.type, 0x40);
    EXPECT_EQ_U(f.seq, 0x00);
    EXPECT_EQ_U(f.cmd, 0x7A);
    EXPECT_EQ_U(f.len, 5);
    uint8_t node_payload_expect[] = { 0x20, 0x00, 0x00, 0x00, 0x40 };
    EXPECT_EQ_BYTES(f.payload, node_payload_expect, 5);

    /* version response: 5E 40 00 24 0D 20 "3001.0407.10" 78 26 */
    uint8_t ver_resp[] = { 0x5E, 0x40, 0x00, 0x24, 0x0D, 0x20, 0x33, 0x30, 0x30, 0x31,
                            0x2E, 0x30, 0x34, 0x30, 0x37, 0x2E, 0x31, 0x30, 0x78, 0x26 };
    ok = ats_frame_parse(ver_resp, sizeof(ver_resp), resp_type, &f);
    EXPECT(ok);
    EXPECT(f.is_long);
    EXPECT_EQ_U(f.cmd, 0x24);
    EXPECT_EQ_U(f.len, 13);
    EXPECT_EQ_U(f.payload[0], 0x20);
    EXPECT(memcmp(&f.payload[1], "3001.0407.10", 12) == 0);

    /* a short ACK must never be mistaken for a long frame */
    uint8_t ack[] = { 0x5E, 0x41, 0x00, 0x31, 0xE0 };
    ok = ats_frame_parse(ack, sizeof(ack), resp_type, &f);
    EXPECT(ok);
    EXPECT(!f.is_long);
    EXPECT_EQ_U(f.type, ATS_TYPE_ACK);
    EXPECT_EQ_U(f.seq, 0x00);

    /* corrupted CRC must be rejected */
    uint8_t bad_ack[] = { 0x5E, 0x41, 0x00, 0x31, 0xE1 }; /* last byte flipped */
    ok = ats_frame_parse(bad_ack, sizeof(bad_ack), resp_type, &f);
    EXPECT(!ok);
}

static void test_candidate_len(void)
{
    uint8_t resp_type = ats_frame_type_resp(ADDR);
    size_t need;

    /* Stuffing makes the wire length content-dependent, so a candidate's
     * length is only known once the whole frame is buffered -- a header
     * alone is NEED_MORE now, where the old 5 + LEN + 2 arithmetic would
     * confidently return a length that is one short per escaped byte. */
    uint8_t short_hdr[] = { 0x5E, 0x41 };
    EXPECT_EQ_U(ats_frame_candidate_len(short_hdr, sizeof(short_hdr), resp_type, &need),
                ATS_FRAME_NEED_MORE);

    uint8_t ack[] = { 0x5E, 0x41, 0x00, 0x31, 0xE0 };
    EXPECT_EQ_U(ats_frame_candidate_len(ack, sizeof(ack), resp_type, &need), ATS_FRAME_GOT_LEN);
    EXPECT_EQ_U(need, 5);

    uint8_t long_hdr_partial[] = { 0x5E, 0x40 };
    EXPECT_EQ_U(ats_frame_candidate_len(long_hdr_partial, sizeof(long_hdr_partial), resp_type, &need),
                ATS_FRAME_NEED_MORE);

    /* long, nothing stuffed: 5 + LEN + 2 */
    uint8_t long_full[] = { 0x5E, 0x40, 0x00, 0x7A, 0x05, 0x20, 0x00, 0x00, 0x00, 0x40, 0x60, 0x96 };
    EXPECT_EQ_U(ats_frame_candidate_len(long_full, sizeof(long_full), resp_type, &need), ATS_FRAME_GOT_LEN);
    EXPECT_EQ_U(need, 5 + 5 + 2);

    /* long, SEQ==0x5E stuffed: one extra wire byte */
    uint8_t esc_full[] = { 0x5E, 0x40, 0x5E, 0xFF, 0x7A, 0x05, 0x20, 0x00, 0x00, 0x00, 0x40, 0x8A, 0xD1 };
    EXPECT_EQ_U(ats_frame_candidate_len(esc_full, sizeof(esc_full), resp_type, &need), ATS_FRAME_GOT_LEN);
    EXPECT_EQ_U(need, 6 + 5 + 2);

    /* bad sync */
    uint8_t garbage[] = { 0x00, 0x40 };
    EXPECT_EQ_U(ats_frame_candidate_len(garbage, sizeof(garbage), resp_type, &need), ATS_FRAME_BAD_SYNC);
}

static void test_seq_5e_escape_round_trip(void)
{
    /* Build a long frame whose SEQ happens to be the sync byte, then parse
     * it back and confirm the escape is transparent to the caller. Also
     * matches the design's own worked example structurally (escape
     * inserted right after SEQ, CRC computed over the unescaped bytes). */
    uint8_t out[ATS_MAX_FRAME_LEN];
    uint8_t payload[] = { 0xC0, 0x00, 0xDF, 0x00 };
    size_t n = ats_frame_build_long(ats_frame_type_resp(ADDR), 0x5E, 0x86,
                                     payload, sizeof(payload), out, sizeof(out));
    EXPECT(n > 0);
    EXPECT_EQ_U(out[2], 0x5E); /* SEQ */
    EXPECT_EQ_U(out[3], 0xFF); /* inserted escape marker */

    ats_frame_t f;
    size_t need;
    ats_frame_len_result_t r = ats_frame_candidate_len(out, n, ats_frame_type_resp(ADDR), &need);
    EXPECT_EQ_U(r, ATS_FRAME_GOT_LEN);
    EXPECT_EQ_U(need, n);
    bool ok = ats_frame_parse(out, need, ats_frame_type_resp(ADDR), &f);
    EXPECT(ok);
    EXPECT_EQ_U(f.seq, 0x5E);
    EXPECT_EQ_U(f.cmd, 0x86);
    EXPECT_EQ_U(f.len, sizeof(payload));
    EXPECT_EQ_BYTES(f.payload, payload, sizeof(payload));
}

/* The frame that proved the escape is NOT SEQ-only (2026-08-14, live
 * ATS3001 over RS232). A CMD 0x0F live event whose TIME field's high byte
 * is a literal 0x5E -- stuffed with 0xFF like any other 0x5E, in the middle
 * of the payload, with SEQ == 0x00 throughout. The old SEQ-only parser read
 * this as 5 + LEN + 2 = 19 bytes, took `00 73` as the CRC, failed, and left
 * the real CRC high byte `ad` in the buffer; the panel then retransmitted
 * the same record every 10 s forever, wedging the whole event stream.
 *
 * Decodes to 2026-08-14 11:53:02, escaped event code 0xFF49
 * (management-software-disconnected). CRC over the unescaped bytes is
 * 0xAD73, which is exactly what the wire carries. */
static void test_payload_5e_escape_regression(void)
{
    uint8_t resp_type = ats_frame_type_resp(ADDR);
    uint8_t wire[] = {
        0x5E, 0x40, 0x00, 0x0F, 0x0C,
        0x0E, 0x49, 0xA1, 0x5E, 0xFF, /* DATE, TIME -- TIME's 0x5E, then its escape */
        0xFF, 0x49, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* DATA1..DATA8 */
        0x73, 0xAD, /* CRC, little-endian */
    };
    uint8_t payload_expect[] = {
        0x0E, 0x49, 0xA1, 0x5E, 0xFF, 0x49, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };

    size_t need;
    EXPECT_EQ_U(ats_frame_candidate_len(wire, sizeof(wire), resp_type, &need), ATS_FRAME_GOT_LEN);
    EXPECT_EQ_U(need, sizeof(wire)); /* 20 raw bytes, not the 19 the arithmetic gave */

    ats_frame_t f;
    EXPECT(ats_frame_parse(wire, need, resp_type, &f));
    EXPECT(f.is_long);
    EXPECT_EQ_U(f.seq, 0x00);
    EXPECT_EQ_U(f.cmd, 0x0F);
    EXPECT_EQ_U(f.len, 0x0C);
    EXPECT_EQ_BYTES(f.payload, payload_expect, sizeof(payload_expect));

    /* Truncated to the length the old code computed, it must ask for more
     * rather than parse a short frame or accept a wrong CRC. */
    EXPECT_EQ_U(ats_frame_candidate_len(wire, sizeof(wire) - 1, resp_type, &need), ATS_FRAME_NEED_MORE);

    /* And the transmit side must reproduce those exact bytes -- the same
     * stuffing gap existed when building (the panel clock write, CMD 0x18,
     * carries a DATE+TIME payload and would have hit it in the same
     * 11:48-11:55 window). */
    uint8_t out[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(resp_type, 0x00, 0x0F, payload_expect, sizeof(payload_expect),
                                     out, sizeof(out));
    EXPECT_EQ_U(n, sizeof(wire));
    EXPECT_EQ_BYTES(out, wire, sizeof(wire));
}

/* A 0x5E landing on each structural field in turn, not just the payload:
 * CMD, LEN and a CRC byte all get stuffed by the same rule. */
static void test_5e_in_every_field_round_trips(void)
{
    uint8_t resp_type = ats_frame_type_resp(ADDR);
    uint8_t out[ATS_MAX_FRAME_LEN];
    ats_frame_t f;
    size_t need;

    /* CMD == 0x5E */
    uint8_t p1[] = { 0x01, 0x02 };
    size_t n = ats_frame_build_long(resp_type, 0x00, 0x5E, p1, sizeof(p1), out, sizeof(out));
    EXPECT_EQ_U(n, 5 + sizeof(p1) + 2 + 1); /* one stuffed byte */
    EXPECT_EQ_U(ats_frame_candidate_len(out, n, resp_type, &need), ATS_FRAME_GOT_LEN);
    EXPECT_EQ_U(need, n);
    EXPECT(ats_frame_parse(out, need, resp_type, &f));
    EXPECT_EQ_U(f.cmd, 0x5E);
    EXPECT_EQ_BYTES(f.payload, p1, sizeof(p1));

    /* LEN == 0x5E (94 payload bytes), with a 0x5E inside the payload too */
    uint8_t big[0x5E];
    memset(big, 0x11, sizeof(big));
    big[0] = 0x5E;
    big[sizeof(big) - 1] = 0x5E;
    n = ats_frame_build_long(resp_type, 0x00, 0x25, big, sizeof(big), out, sizeof(out));
    EXPECT_EQ_U(n, 5 + sizeof(big) + 2 + 3); /* LEN + two payload bytes stuffed */
    EXPECT_EQ_U(ats_frame_candidate_len(out, n, resp_type, &need), ATS_FRAME_GOT_LEN);
    EXPECT_EQ_U(need, n);
    EXPECT(ats_frame_parse(out, need, resp_type, &f));
    EXPECT_EQ_U(f.len, sizeof(big));
    EXPECT_EQ_BYTES(f.payload, big, sizeof(big));

    /* Every short-frame TYPE, to catch a CRC byte that happens to be 0x5E:
     * whatever the stuffing does, the frame must round-trip. */
    for (unsigned type = 0; type < 256; type++) {
        if (type == resp_type) {
            continue; /* that TYPE means "long frame" on this link */
        }
        n = ats_frame_build_short((uint8_t)type, 0x00, out, sizeof(out));
        EXPECT(n >= 5);
        EXPECT_EQ_U(ats_frame_candidate_len(out, n, resp_type, &need), ATS_FRAME_GOT_LEN);
        EXPECT_EQ_U(need, n);
        EXPECT(ats_frame_parse(out, need, resp_type, &f));
        EXPECT_EQ_U(f.type, type);
        EXPECT_EQ_U(f.seq, 0x00);
    }
}

static void test_password_encoding(void)
{
    uint8_t bcd[5];
    bool ok = ats_panel_encode_password("0123456789", bcd);
    EXPECT(ok);
    uint8_t expect[] = { 0x10, 0x32, 0x54, 0x76, 0x98 };
    EXPECT_EQ_BYTES(bcd, expect, 5);

    EXPECT(!ats_panel_encode_password("123", bcd));      /* wrong length */
    EXPECT(!ats_panel_encode_password("12345678ab", bcd)); /* non-digit */
}

int main(void)
{
    test_build_matches_capture();
    test_parse_matches_capture();
    test_candidate_len();
    test_seq_5e_escape_round_trip();
    test_payload_5e_escape_regression();
    test_5e_in_every_field_round_trips();
    test_password_encoding();
    return test_summary("test_frame");
}
