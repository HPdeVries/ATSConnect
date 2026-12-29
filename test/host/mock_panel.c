#include "mock_panel.h"

#include <string.h>

static void append(mock_panel_t *m, const uint8_t *buf, size_t n)
{
    size_t space = MOCK_PANEL_OUT_CAP - m->out_len;
    size_t take = (n < space) ? n : space;
    memcpy(&m->out[m->out_len], buf, take);
    m->out_len += take;
}

static void on_frame(void *ctx, const ats_frame_t *frame, const uint8_t *raw, size_t raw_len)
{
    (void)raw;
    (void)raw_len;
    mock_panel_t *m = (mock_panel_t *)ctx;
    if (m->silent) {
        return;
    }

    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n;
    uint8_t resp_type = ats_frame_type_resp(m->addr);

    if (!frame->is_long) {
        if (frame->type == ATS_TYPE_KEEPALIVE) {
            n = ats_frame_build_short(ATS_TYPE_ACK, frame->seq, buf, sizeof(buf));
            append(m, buf, n);
        } else if (frame->type == ATS_TYPE_EVENT_ACK) {
            m->event_ack_count++;
        } else if (frame->type == 0x23) {
            m->short_event_poll_count++;
        } else if (frame->type == 0x33) {
            m->titan_event_ack_count++;
        }
        return;
    }

    if (m->command_log_count < sizeof(m->command_log)) {
        m->command_log[m->command_log_count++] = frame->cmd;
    }

    switch (frame->cmd) {
    case 0x01: { /* login */
        if (frame->len != 6 || frame->payload[0] != m->addr ||
            memcmp(&frame->payload[1], m->expect_password, 5) != 0) {
            /* Wrong password or wrong address: silence, no lockout
             *. */
            m->login_rejected_count++;
            return;
        }
        m->login_ok_count++;
        n = ats_frame_build_short(ATS_TYPE_ACK, frame->seq, buf, sizeof(buf));
        append(m, buf, n);
        break;
    }
    case 0x91: { /* UI-control push activation */
        static const uint8_t expected[3] = { 0x81, 0x00, 0xFE };
        if (frame->len != sizeof(expected) || memcmp(frame->payload, expected, sizeof(expected)) != 0) {
            break; /* wrong shape: real panel behaviour is unknown; stay silent */
        }
        m->ui_control_count++;
        if (m->ui_control_silent_attempts > 0) {
            m->ui_control_silent_attempts--;
            break;
        }
        n = ats_frame_build_short(ATS_TYPE_ACK, frame->seq, buf, sizeof(buf));
        append(m, buf, n);
        break;
    }
    case 0x7A: { /* node-type: ACKs first, then a separate response frame
                  * ("the 0x7A step ACKs first and
                  * answers second"). Payload from the real ATS3001 over
                  * RS232.5. */
        m->node_type_count++;
        n = ats_frame_build_short(ATS_TYPE_ACK, frame->seq, buf, sizeof(buf));
        append(m, buf, n);

        uint8_t payload[] = { 0x20, 0x00, 0x00, 0x00, 0x40 };
        n = ats_frame_build_long(resp_type, frame->seq, 0x7A, payload, sizeof(payload), buf, sizeof(buf));
        append(m, buf, n);
        break;
    }
    case 0x23: { /* version.5's captured "3001.0407.10" */
        m->version_count++;
        uint8_t payload[13];
        payload[0] = 0x20;
        memcpy(&payload[1], "3001.0407.10", 12);
        n = ats_frame_build_long(resp_type, frame->seq, 0x24, payload, sizeof(payload), buf, sizeof(buf));
        append(m, buf, n);
        break;
    }
    case 0x25: { /* generic table/register read */
        if (frame->len == 1 && frame->payload[0] == 0x72) {
            /* Supply + per-zone EOL resistance --
             * panel_diag.c's SUPPLY_EOL phase ("Panel status" plan). One
             * fixture zone (kOhm byte 130 -> 4.7), then
             * [voltage=228, current=100, undecoded, undecoded]. */
            uint8_t payload[] = { 0x00, 130, 228, 100, 0x00, 0x00 };
            n = ats_frame_build_long(resp_type, frame->seq, 0x72, payload, sizeof(payload), buf, sizeof(buf));
            append(m, buf, n);
            break;
        }
        if (frame->len == 1 && frame->payload[0] == 0x18) {
            /* Mode A single-register read of the system clock,
 * the design's own use: panel_events
             * reads this once to seed the backlog cutoff. Same DATE/TIME as
             * mock_panel_push_event()'s fixture (2026-08-12 13:45:58) so a
             * pushed event reads as "at t0", not accidentally in the past. */
            uint8_t payload[] = { 0x0C, 0xC9, 0xBD, 0x6D };
            n = ats_frame_build_long(resp_type, frame->seq, 0x18, payload, sizeof(payload), buf, sizeof(buf));
            append(m, buf, n);
            break;
        }
        if (frame->len != 5 && frame->len != 3) {
            break; /* unrecognised request shape -- stay silent */
        }
        uint8_t table = frame->payload[0];
        uint16_t start = (frame->len == 5)
            ? (uint16_t)(frame->payload[1] | ((uint16_t)frame->payload[2] << 8))
            : frame->payload[1];
        if (start > 1) {
            /* Past this mock's single fixture record -- a bare ACK, same
             * as the real panel past the last slot 
             * (confirmed live 2026-08-13 to apply to all four tables, not
             * just ranged Mode C reads as the spec text was written about). */
            n = ats_frame_build_short(ATS_TYPE_ACK, frame->seq, buf, sizeof(buf));
            append(m, buf, n);
            break;
        }

        const uint8_t *rec = NULL;
        uint8_t reclen = 0;

        /* Zone 1 "Hall Closet", word 225 "Hall" +
         * custom word 903 "Closet" ("The zone-name
         * pointers, confirmed by a coincidence"). */
        static const uint8_t zone1[24] = {
            0x01, 0x00, 0x0D, 0x01, 0x00, 0x00, 0xE1, 0x00,
            0x87, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x02,
            0xD0, 0x00, 0x10, 0x0F, 0x00, 0x01, 0x00, 0x00,
        };
        /* Area 1 "Ground Floor", real record from
         * a real panel. */
        static const uint8_t area1[30] = {
            0x01, 0x86, 0x03, 0x1E, 0x1E, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x01, 0x00, 0x8F, 0x4A, 0x4A, 0x0D,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        };
        /* Custom words, slots 3 and 4 -- the design's real table
         * from a real panel (index 899+slot). Sent as one 2-record page. */
        static const uint8_t words34[2][17] = {
            { 0x03, 'G', 'r', 'o', 'u', 'n', 'd', ' ', 'F', 'l', 'o', 'o', 'r', 0, 0, 0, 0 },
            { 0x04, 'C', 'l', 'o', 's', 'e', 't', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        };
        /* One synthetic user, TABLE=0x17 -- the design's
         * TextNullterminated shape (a 0x04 tag byte, then ASCII, then
         * NUL), RECLEN=28 matching the real user:record-full length. */
        static const uint8_t user1[28] = {
            0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 'T', 'e',
            's', 't', ' ', 'U', 's', 'e', 'r', 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        };

        uint8_t multi[2 * sizeof(words34[0])];
        switch (table) {
        case 0x30: rec = zone1; reclen = sizeof(zone1); break;
        case 0x31: rec = area1; reclen = sizeof(area1); break;
        case 0x17: rec = user1; reclen = sizeof(user1); break;
        case 0x38:
            reclen = sizeof(words34[0]);
            memcpy(multi, words34[0], reclen);
            memcpy(multi + reclen, words34[1], reclen);
            rec = multi;
            break;
        default:
            break; /* table not in this mock's fixture set -- stay silent */
        }
        if (rec == NULL) {
            break;
        }

        unsigned rec_count = (table == 0x38) ? 2 : 1;
        uint8_t resp_payload[2 + 2 * sizeof(area1)]; /* big enough for the largest fixture, x2 */
        resp_payload[0] = table;
        resp_payload[1] = reclen;
        memcpy(&resp_payload[2], rec, (size_t)reclen * rec_count);
        n = ats_frame_build_long(resp_type, frame->seq, 0x7D, resp_payload,
                                  (uint8_t)(2 + reclen * rec_count), buf, sizeof(buf));
        append(m, buf, n);
        break;
    }
    case 0x09: { /* zone status poll */
        if (frame->len != 4) {
            break; /* unrecognised request shape -- stay silent */
        }
        uint16_t start = (uint16_t)(frame->payload[0] | ((uint16_t)frame->payload[1] << 8));
        uint16_t end = (uint16_t)(frame->payload[2] | ((uint16_t)frame->payload[3] << 8));
        if (end < start) {
            break; /* malformed range -- real panel answers with silence too */
        }
        unsigned count = (unsigned)(end - start) + 1;
        uint8_t resp_payload[2 + 256];
        if (count > sizeof(resp_payload) - 2) {
            count = sizeof(resp_payload) - 2; /* defensive cap, not exercised by this mock's fixtures */
        }
        resp_payload[0] = (uint8_t)(start & 0xFF);
        resp_payload[1] = (uint8_t)(start >> 8);
        for (unsigned i = 0; i < count; i++) {
            /* Zone 1 (this mock's only discovered zone) reads normal/closed;
             * everything else in range reads "not programmed",
 * matching a panel where only zone 1 exists. */
            resp_payload[2 + i] = ((uint16_t)(start + i) == 1) ? 0x63 : 0x23;
        }
        n = ats_frame_build_long(resp_type, frame->seq, 0x0A, resp_payload,
                                  (uint8_t)(2 + count), buf, sizeof(buf));
        append(m, buf, n);
        break;
    }
    case 0x18: { /* system clock write:
 * "ack: plain 0x41, same as every other write command" */
        if (frame->len != 4) {
            break; /* unrecognised request shape -- stay silent */
        }
        n = ats_frame_build_short(ATS_TYPE_ACK, frame->seq, buf, sizeof(buf));
        append(m, buf, n);
        break;
    }
    case 0x60: { /* area status poll */
        if (frame->len != 2 || frame->payload[0] != frame->payload[1]) {
            break; /* unrecognised request shape -- stay silent */
        }
        uint8_t area = frame->payload[0];
        /* This mock's only discovered area (1) reads disarmed; anything
         * else stays silent, same as a panel with no such area to answer
         * for -- exercising a real per-area timeout/skip needs a
         * purpose-built harness (test/host/test_panel_poll.c), not this
         * shared mock. */
        if (area != 1) {
            break;
        }
        uint8_t resp_payload[2] = { area, 0x00 };
        n = ats_frame_build_long(resp_type, frame->seq, 0x61, resp_payload, sizeof(resp_payload), buf, sizeof(buf));
        append(m, buf, n);
        break;
    }
    case 0x64: { /* DGP presence -- panel_diag.c's
                  * DGP_PRESENCE phase ("Panel status" plan). One fixture
                  * device (1) present. */
        if (frame->len != 2) {
            break; /* unrecognised request shape -- stay silent */
        }
        uint8_t payload[] = { 0x01, 0x01, 0x00, 0x00 }; /* start-index byte, then device 1: present */
        n = ats_frame_build_long(resp_type, frame->seq, 0x65, payload, sizeof(payload), buf, sizeof(buf));
        append(m, buf, n);
        break;
    }
    case 0x62: { /* RAS presence -- panel_diag.c's
                  * RAS_PRESENCE phase ("Panel status" plan). One fixture
                  * keypad (1) present. */
        if (frame->len != 2) {
            break; /* unrecognised request shape -- stay silent */
        }
        uint8_t payload[] = { 0x01, 0x01 }; /* start-index byte, then device 1: present */
        n = ats_frame_build_long(resp_type, frame->seq, 0x63, payload, sizeof(payload), buf, sizeof(buf));
        append(m, buf, n);
        break;
    }
    default:
        /* Unhandled command: this minimal mock stays silent rather than
         * guessing a reply (discovery/polling
         * commands arrive in later steps). */
        break;
    }
}

void mock_panel_init(mock_panel_t *m, uint8_t addr, const char *password_digits10)
{
    memset(m, 0, sizeof(*m));
    m->addr = addr;
    ats_panel_encode_password(password_digits10, m->expect_password);
    ats_framer_init(&m->rx, ats_frame_type_cmd(addr), m, on_frame, NULL);
}

void mock_panel_set_silent(mock_panel_t *m, bool silent)
{
    m->silent = silent;
}

void mock_panel_set_ui_control_silent_attempts(mock_panel_t *m, unsigned attempts)
{
    m->ui_control_silent_attempts = attempts;
}

void mock_panel_feed(mock_panel_t *m, const uint8_t *data, size_t len)
{
    ats_framer_feed(&m->rx, data, len);
}

size_t mock_panel_take_output(mock_panel_t *m, uint8_t *out, size_t out_cap)
{
    size_t n = (m->out_len < out_cap) ? m->out_len : out_cap;
    memcpy(out, m->out, n);
    if (n < m->out_len) {
        memmove(m->out, m->out + n, m->out_len - n);
    }
    m->out_len -= n;
    return n;
}

void mock_panel_push_event(mock_panel_t *m, uint8_t seq)
{
    if (m->silent) {
        return;
    }
    /* the design notes.5's captured event, verbatim: DATE 0xC90C / TIME 0x6DBD ->
     * 2026-08-12 13:45:58, DATA1=0x0B area-armed, resulting mask 0x0002,
     * area 2. */
    uint8_t payload[] = { 0x0C, 0xC9, 0xBD, 0x6D, 0x0B, 0x02, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00 };
    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(ats_frame_type_resp(m->addr), seq, 0x0F, payload, sizeof(payload),
                                     buf, sizeof(buf));
    append(m, buf, n);
}

void mock_panel_push_batch_complete(mock_panel_t *m, uint8_t seq)
{
    if (m->silent) {
        return;
    }
    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_short(ATS_TYPE_BATCH_COMPLETE, seq, buf, sizeof(buf));
    append(m, buf, n);
}
