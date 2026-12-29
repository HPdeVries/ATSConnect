/* the address-scan state machine
 * alone, driven with synthetic ats_frame_t replies -- same style as
 * test_panel_clock.c/test_panel_poll.c (framing itself is covered
 * elsewhere, test_frame.c/test_framer.c).
 *
 * Covers: bad password rejected at init, the wake-up/login pair sent per
 * address with the address correctly encoded in the login's TYPE byte, the
 * full 0-3 scan with no reply (timing and total send count), an ACK landing
 * partway through adopting that address and suppressing all further sends,
 * and non-matching frames/wrong states being ignored rather than
 * mistakenly ending the scan.
 */

#include <string.h>

#include "ats_frame.h"
#include "panel_addr_scan.h"
#include "test_util.h"

typedef struct {
    unsigned count;
    uint8_t  bufs[16][ATS_MAX_FRAME_LEN];
    size_t   lens[16];
} send_log_t;

static void stub_write(void *ctx, const uint8_t *buf, size_t len)
{
    send_log_t *log = (send_log_t *)ctx;
    if (log->count < 16) {
        size_t n = (len < sizeof(log->bufs[0])) ? len : sizeof(log->bufs[0]);
        memcpy(log->bufs[log->count], buf, n);
        log->lens[log->count] = n;
    }
    log->count++;
}

static void test_init_rejects_bad_password(void)
{
    ats_addr_scan_t s;
    ats_panel_transport_t t = { .ctx = NULL, .write = NULL };
    EXPECT(!ats_addr_scan_init(&s, &t, "123"));
    EXPECT(!ats_addr_scan_init(&s, &t, "12345678901"));
    EXPECT(!ats_addr_scan_init(&s, &t, "12345abcde"));
    EXPECT(ats_addr_scan_init(&s, &t, "0123456789"));
}

/* Nobody ACKs at any address: the scan must try all four in order (wake-up
 * then login each), land on DONE with no result, and take the full ~8.8s
 * (4 * (200ms settle + 2000ms login timeout)) the spec's "~8s worst case"
 * describes. */
static void test_full_scan_no_reply(void)
{
    ats_addr_scan_t s;
    send_log_t log;
    memset(&log, 0, sizeof(log));
    ats_panel_transport_t t = { .ctx = &log, .write = stub_write };
    EXPECT(ats_addr_scan_init(&s, &t, "0123456789"));

    int64_t now = 0;
    ats_addr_scan_start(&s, now);
    EXPECT_EQ_U(s.state, ATS_ADDR_SCAN_WAKEUP);
    EXPECT_EQ_U(log.count, 1); /* wake-up for address 0 */

    unsigned iterations = 0;
    while (!ats_addr_scan_is_done(&s) && iterations < 1000) {
        now += 50;
        ats_addr_scan_tick(&s, now);
        iterations++;
    }

    EXPECT_EQ_U(s.state, ATS_ADDR_SCAN_DONE);
    uint8_t found_addr = 0xFF;
    EXPECT(!ats_addr_scan_result(&s, &found_addr));
    EXPECT_EQ_U(found_addr, 0xFF); /* untouched on failure */

    /* wake-up + login per address, 4 addresses. */
    EXPECT_EQ_U(log.count, 8);
    EXPECT_EQ_U(log.bufs[1][1], ats_frame_type_cmd(0));
    EXPECT_EQ_U(log.bufs[3][1], ats_frame_type_cmd(1));
    EXPECT_EQ_U(log.bufs[5][1], ats_frame_type_cmd(2));
    EXPECT_EQ_U(log.bufs[7][1], ats_frame_type_cmd(3));

    EXPECT(now >= 8800 && now < 9200);
}

/* An ACK on the third address tried (2) adopts it immediately -- no login
 * is ever sent for address 3, and nothing further is sent once DONE. */
static void test_ack_adopts_address_and_stops(void)
{
    ats_addr_scan_t s;
    send_log_t log;
    memset(&log, 0, sizeof(log));
    ats_panel_transport_t t = { .ctx = &log, .write = stub_write };
    EXPECT(ats_addr_scan_init(&s, &t, "0123456789"));

    int64_t now = 0;
    ats_addr_scan_start(&s, now); /* wake-up addr 0 */

    now += 200; ats_addr_scan_tick(&s, now); /* login addr 0 */
    now += 2000; ats_addr_scan_tick(&s, now); /* timeout -> wake-up addr 1 */
    EXPECT_EQ_U(s.addr, 1);

    now += 200; ats_addr_scan_tick(&s, now); /* login addr 1 */
    now += 2000; ats_addr_scan_tick(&s, now); /* timeout -> wake-up addr 2 */
    EXPECT_EQ_U(s.addr, 2);
    EXPECT_EQ_U(s.state, ATS_ADDR_SCAN_WAKEUP);

    now += 200; ats_addr_scan_tick(&s, now); /* login addr 2 */
    EXPECT_EQ_U(s.state, ATS_ADDR_SCAN_LOGIN);

    unsigned sends_before_ack = log.count;

    ats_frame_t ack = { .type = ATS_TYPE_ACK, .seq = 0, .is_long = false };
    ats_addr_scan_on_frame(&s, &ack, now + 10);

    EXPECT(ats_addr_scan_is_done(&s));
    uint8_t found_addr = 0xFF;
    EXPECT(ats_addr_scan_result(&s, &found_addr));
    EXPECT_EQ_U(found_addr, 2);
    EXPECT_EQ_U(log.count, sends_before_ack); /* the ACK itself provoked no send */

    /* Further ticking must not resume the scan or send anything else. */
    ats_addr_scan_tick(&s, now + 5000);
    EXPECT_EQ_U(log.count, sends_before_ack);
}

/* Frames that don't match (wrong state, a long frame, a short frame of the
 * wrong TYPE) must be ignored, not mistaken for the login ACK. */
static void test_ignores_non_matching_frames(void)
{
    ats_addr_scan_t s;
    send_log_t log;
    memset(&log, 0, sizeof(log));
    ats_panel_transport_t t = { .ctx = &log, .write = stub_write };
    EXPECT(ats_addr_scan_init(&s, &t, "0123456789"));

    ats_frame_t ack = { .type = ATS_TYPE_ACK, .seq = 0, .is_long = false };

    /* Before start(): IDLE, must not crash or mark found. */
    ats_addr_scan_on_frame(&s, &ack, 0);
    EXPECT(!ats_addr_scan_is_done(&s));

    ats_addr_scan_start(&s, 0); /* WAKEUP, still no login outstanding */
    ats_addr_scan_on_frame(&s, &ack, 0);
    EXPECT_EQ_U(s.state, ATS_ADDR_SCAN_WAKEUP);

    ats_addr_scan_tick(&s, 200); /* sends login, now LOGIN */
    EXPECT_EQ_U(s.state, ATS_ADDR_SCAN_LOGIN);

    ats_frame_t long_frame = { .type = ats_frame_type_resp(0), .seq = 0, .is_long = true };
    ats_addr_scan_on_frame(&s, &long_frame, 200);
    EXPECT_EQ_U(s.state, ATS_ADDR_SCAN_LOGIN);

    ats_frame_t wrong_short_type = { .type = ATS_TYPE_KEEPALIVE, .seq = 0, .is_long = false };
    ats_addr_scan_on_frame(&s, &wrong_short_type, 200);
    EXPECT_EQ_U(s.state, ATS_ADDR_SCAN_LOGIN);

    /* The real ACK is still accepted afterwards. */
    ats_addr_scan_on_frame(&s, &ack, 200);
    EXPECT(ats_addr_scan_is_done(&s));
    uint8_t found_addr = 0xFF;
    EXPECT(ats_addr_scan_result(&s, &found_addr));
    EXPECT_EQ_U(found_addr, 0);
}

int main(void)
{
    test_init_rejects_bad_password();
    test_full_scan_no_reply();
    test_ack_adopts_address_and_stops();
    test_ignores_non_matching_frames();
    return test_summary("test_panel_addr_scan");
}
