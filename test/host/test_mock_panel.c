/* "Mock panel (host-side) | Replays the design notes.5" --
 * drive the mock with the exact captured request bytes (real RS232 capture,
 * panel address 1, SEQ=0 throughout) and confirm its replies are
 * byte-identical to the real panel's, not just structurally similar. */

#include <string.h>

#include "mock_panel.h"
#include "test_util.h"

static void feed_and_check(mock_panel_t *m, const uint8_t *req, size_t req_len,
                            const uint8_t *expect, size_t expect_len, const char *label)
{
    mock_panel_feed(m, req, req_len);
    uint8_t out[128];
    size_t n = mock_panel_take_output(m, out, sizeof(out));
    if (n != expect_len) {
        fprintf(stderr, "FAIL %s: got %zu bytes, expected %zu\n", label, n, expect_len);
        g_fail_count++;
        return;
    }
    for (size_t i = 0; i < expect_len; i++) {
        if (out[i] != expect[i]) {
            fprintf(stderr, "FAIL %s: byte %zu = 0x%02x, expected 0x%02x\n", label, i, out[i], expect[i]);
            g_fail_count++;
        }
    }
}

static void test_handshake_replay(void)
{
    mock_panel_t m;
    mock_panel_init(&m, 1, "0123456789");

    uint8_t login_req[] = { 0x5E, 0x60, 0x00, 0x01, 0x06, 0x01, 0x10, 0x32, 0x54, 0x76, 0x98, 0x7C, 0xC5 };
    uint8_t login_ack[] = { 0x5E, 0x41, 0x00, 0x31, 0xE0 };
    feed_and_check(&m, login_req, sizeof(login_req), login_ack, sizeof(login_ack), "login");

    uint8_t node_req[]  = { 0x5E, 0x60, 0x00, 0x7A, 0x00, 0x3D, 0x44 };
    uint8_t node_reply[] = {
        0x5E, 0x41, 0x00, 0x31, 0xE0,                                           /* ACK */
        0x5E, 0x40, 0x00, 0x7A, 0x05, 0x20, 0x00, 0x00, 0x00, 0x40, 0x60, 0x96, /* response */
    };
    feed_and_check(&m, node_req, sizeof(node_req), node_reply, sizeof(node_reply), "node-type");

    uint8_t ver_req[]  = { 0x5E, 0x60, 0x00, 0x23, 0x00, 0x07, 0x14 };
    uint8_t ver_reply[] = { 0x5E, 0x40, 0x00, 0x24, 0x0D, 0x20, 0x33, 0x30, 0x30, 0x31,
                             0x2E, 0x30, 0x34, 0x30, 0x37, 0x2E, 0x31, 0x30, 0x78, 0x26 };
    feed_and_check(&m, ver_req, sizeof(ver_req), ver_reply, sizeof(ver_reply), "version");

    uint8_t ka_req[]   = { 0x5E, 0x64, 0x00, 0x2B, 0x70 };
    uint8_t ka_ack[]   = { 0x5E, 0x41, 0x00, 0x31, 0xE0 };
    feed_and_check(&m, ka_req, sizeof(ka_req), ka_ack, sizeof(ka_ack), "keepalive");

    EXPECT_EQ_U(m.login_ok_count, 1);
    EXPECT_EQ_U(m.login_rejected_count, 0);
}

static void test_event_and_batch_complete_replay(void)
{
    mock_panel_t m;
    mock_panel_init(&m, 1, "0123456789");

    mock_panel_push_event(&m, 0x00);
    uint8_t event_expect[] = { 0x5E, 0x40, 0x00, 0x0F, 0x0C, 0x0C, 0xC9, 0xBD, 0x6D,
                                0x0B, 0x02, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x2E, 0x80 };
    uint8_t out[64];
    size_t n = mock_panel_take_output(&m, out, sizeof(out));
    EXPECT_EQ_U(n, sizeof(event_expect));
    EXPECT_EQ_BYTES(out, event_expect, sizeof(event_expect));

    mock_panel_push_batch_complete(&m, 0x00);
    uint8_t batch_expect[] = { 0x5E, 0x45, 0x00, 0x33, 0x20 };
    n = mock_panel_take_output(&m, out, sizeof(out));
    EXPECT_EQ_U(n, sizeof(batch_expect));
    EXPECT_EQ_BYTES(out, batch_expect, sizeof(batch_expect));
}

static void test_wrong_password_is_silent(void)
{
    /* A wrong password draws no reply at
     * all, and there is no lockout -- a correct login right afterwards
     * still works. */
    mock_panel_t m;
    mock_panel_init(&m, 1, "0123456789");

    /* Build a login frame with the real encoder so only the password bytes
     * are wrong, not the CRC (a bad CRC would be a different, uninteresting
     * failure mode). */
    uint8_t payload[6];
    payload[0] = 1;
    memset(&payload[1], 0xFF, 5); /* not a valid BCD-encoded password */
    uint8_t built[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(ats_frame_type_cmd(1), 0x00, 0x01, payload, sizeof(payload),
                                     built, sizeof(built));

    mock_panel_feed(&m, built, n);
    uint8_t out[16];
    size_t got = mock_panel_take_output(&m, out, sizeof(out));
    EXPECT_EQ_U(got, 0);
    EXPECT_EQ_U(m.login_rejected_count, 1);
    EXPECT_EQ_U(m.login_ok_count, 0);

    /* No lockout: a correct login immediately after still works. */
    uint8_t good_login[] = { 0x5E, 0x60, 0x00, 0x01, 0x06, 0x01, 0x10, 0x32, 0x54, 0x76, 0x98, 0x7C, 0xC5 };
    mock_panel_feed(&m, good_login, sizeof(good_login));
    got = mock_panel_take_output(&m, out, sizeof(out));
    EXPECT_EQ_U(got, 5); /* short ACK */
    EXPECT_EQ_U(m.login_ok_count, 1);
}

static void test_silent_mode_swallows_everything(void)
{
    mock_panel_t m;
    mock_panel_init(&m, 1, "0123456789");
    mock_panel_set_silent(&m, true);

    uint8_t ka_req[] = { 0x5E, 0x64, 0x00, 0x2B, 0x70 };
    mock_panel_feed(&m, ka_req, sizeof(ka_req));
    uint8_t out[16];
    EXPECT_EQ_U(mock_panel_take_output(&m, out, sizeof(out)), 0);

    mock_panel_push_event(&m, 0x00);
    EXPECT_EQ_U(mock_panel_take_output(&m, out, sizeof(out)), 0);
}

int main(void)
{
    test_handshake_replay();
    test_event_and_batch_complete_replay();
    test_wrong_password_is_silent();
    test_silent_mode_swallows_everything();
    return test_summary("test_mock_panel");
}
