#include "panel_addr_scan.h"

#include <string.h>

/* Per-address login timeout: "2s timeout per address;
 * a real ACK arrives in well under that, so a full scan takes ~8s worst
 * case." */
#define ATS_ADDR_SCAN_TIMEOUT_MS 2000

/* Same settle delay as panel_session.c's ATS_STEP_SETTLE_MS, and for the
 * same reason: confirmed necessary on real hardware between every handshake
 * step, not just wake-up -> login (see that file's own comment on
 * ATS_STEP_SETTLE_MS). */
#define ATS_ADDR_SCAN_SETTLE_MS 200

/* Every RS232 request uses SEQ==0 -- confirmed on real hardware, see
 * panel_session.c's next_seq(). No reason for the scan to differ. */
#define ATS_ADDR_SCAN_SEQ 0

static void send_wakeup(ats_addr_scan_t *s, int64_t now_ms)
{
    uint8_t buf[8];
    size_t n = ats_frame_build_wakeup(buf, sizeof(buf), 5);
    if (s->transport.write) {
        s->transport.write(s->transport.ctx, buf, n);
    }
    s->state = ATS_ADDR_SCAN_WAKEUP;
    s->pending_until_ms = now_ms + ATS_ADDR_SCAN_SETTLE_MS;
}

static void send_login(ats_addr_scan_t *s, int64_t now_ms)
{
    uint8_t payload[6];
    payload[0] = s->addr;
    memcpy(&payload[1], s->password_bcd, 5);

    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(ats_frame_type_cmd(s->addr), ATS_ADDR_SCAN_SEQ, 0x01,
                                     payload, sizeof(payload), buf, sizeof(buf));
    if (s->transport.write) {
        s->transport.write(s->transport.ctx, buf, n);
    }
    ats_panel_cmd_claim(&s->cmd, ATS_ADDR_SCAN_SEQ, now_ms, ATS_ADDR_SCAN_TIMEOUT_MS);
    s->state = ATS_ADDR_SCAN_LOGIN;
}

/* Called when the current address's login timed out with no ACK. Moves to
 * the next address (0..3), or to DONE (not found) once 3 has been tried. */
static void advance(ats_addr_scan_t *s, int64_t now_ms)
{
    if (s->addr >= 3) {
        s->state = ATS_ADDR_SCAN_DONE;
        return;
    }
    s->addr++;
    send_wakeup(s, now_ms);
}

bool ats_addr_scan_init(ats_addr_scan_t *s, const ats_panel_transport_t *transport,
                         const char *password10)
{
    memset(s, 0, sizeof(*s));
    if (!ats_panel_encode_password(password10, s->password_bcd)) {
        return false;
    }
    s->transport = *transport;
    ats_panel_cmd_init(&s->cmd);
    s->state = ATS_ADDR_SCAN_IDLE;
    return true;
}

void ats_addr_scan_start(ats_addr_scan_t *s, int64_t now_ms)
{
    if (s->state != ATS_ADDR_SCAN_IDLE) {
        return;
    }
    s->addr = 0;
    send_wakeup(s, now_ms);
}

void ats_addr_scan_on_frame(ats_addr_scan_t *s, const ats_frame_t *frame, int64_t now_ms)
{
    (void)now_ms;
    if (s->state != ATS_ADDR_SCAN_LOGIN) {
        return;
    }
    if (!frame->is_long && frame->type == ATS_TYPE_ACK && ats_panel_cmd_matches(&s->cmd, frame->seq)) {
        ats_panel_cmd_release(&s->cmd);
        s->found = true;
        s->found_addr = s->addr;
        s->state = ATS_ADDR_SCAN_DONE;
    }
}

void ats_addr_scan_tick(ats_addr_scan_t *s, int64_t now_ms)
{
    switch (s->state) {
    case ATS_ADDR_SCAN_IDLE:
    case ATS_ADDR_SCAN_DONE:
        break;
    case ATS_ADDR_SCAN_WAKEUP:
        if (now_ms >= s->pending_until_ms) {
            send_login(s, now_ms);
        }
        break;
    case ATS_ADDR_SCAN_LOGIN:
        if (ats_panel_cmd_check_timeout(&s->cmd, now_ms)) {
            advance(s, now_ms);
        }
        break;
    }
}

bool ats_addr_scan_result(const ats_addr_scan_t *s, uint8_t *out_addr)
{
    if (!s->found) {
        return false;
    }
    if (out_addr) {
        *out_addr = s->found_addr;
    }
    return true;
}
