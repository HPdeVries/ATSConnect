#include "panel_diag.h"

#include <string.h>

#include "fault_vocab.h"

/* Same generous per-request timeout and 3-attempt retry as every other
 * table/status read in this codebase. */
#define ATS_DIAG_REQ_TIMEOUT_MS   5000
#define ATS_DIAG_MAX_ATTEMPTS     3

/* Same pacing rationale as every other module's *_SETTLE_MS. */
#define ATS_DIAG_SETTLE_MS 200

/* kOhm = (byte - 83) / 10, confirmed 16/16 against
 * Titan's own report (ats_monitor.py's own EOL_OFFSET/EOL_DIVISOR). */
#define ATS_DIAG_EOL_OFFSET 83

static void arm_send(ats_panel_diag_t *d, int64_t now_ms)
{
    d->pending_send = true;
    d->pending_until_ms = now_ms + ATS_DIAG_SETTLE_MS;
}

static void start_phase(ats_panel_diag_t *d, ats_diag_phase_t phase, int64_t now_ms)
{
    d->phase = phase;
    d->req_attempt = 0;
    arm_send(d, now_ms);
}

static void finish_run(ats_panel_diag_t *d, int64_t now_ms)
{
    d->phase = ATS_DIAG_PHASE_IDLE;
    d->due_ms = INT64_MAX; /* one-shot per trigger -- not periodic within a session */
    if (d->on_result) {
        d->on_result(d->on_result_ctx, d->supply_ok, d->supply_mv, d->supply_ma,
                     d->dgp_present, d->dgp_count, d->ras_present, d->ras_count);
    }
    (void)now_ms;
}

static void send_supply_eol(ats_panel_diag_t *d, int64_t now_ms)
{
    uint8_t payload[1] = { 0x72 };
    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(d->cmd_type, 0, 0x25, payload, sizeof(payload), buf, sizeof(buf));
    if (d->transport.write) {
        d->transport.write(d->transport.ctx, buf, n);
    }
    ats_panel_cmd_claim(d->cmd, 0, now_ms, ATS_DIAG_REQ_TIMEOUT_MS);
    d->awaiting_response = true;
}

static void send_dgp_presence(ats_panel_diag_t *d, int64_t now_ms)
{
    uint8_t payload[2] = { 0x01, 0x10 };
    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(d->cmd_type, 0, 0x64, payload, sizeof(payload), buf, sizeof(buf));
    if (d->transport.write) {
        d->transport.write(d->transport.ctx, buf, n);
    }
    ats_panel_cmd_claim(d->cmd, 0, now_ms, ATS_DIAG_REQ_TIMEOUT_MS);
    d->awaiting_response = true;
}

static void send_ras_presence(ats_panel_diag_t *d, int64_t now_ms)
{
    uint8_t payload[2] = { 0x01, 0x10 };
    uint8_t buf[ATS_MAX_FRAME_LEN];
    size_t n = ats_frame_build_long(d->cmd_type, 0, 0x62, payload, sizeof(payload), buf, sizeof(buf));
    if (d->transport.write) {
        d->transport.write(d->transport.ctx, buf, n);
    }
    ats_panel_cmd_claim(d->cmd, 0, now_ms, ATS_DIAG_REQ_TIMEOUT_MS);
    d->awaiting_response = true;
}

void ats_panel_diag_init(ats_panel_diag_t *d, uint8_t cmd_type,
                          const ats_panel_transport_t *transport, ats_panel_cmd_t *cmd,
                          ats_panel_model_t *model, ats_panel_diag_cb_t on_result, void *on_result_ctx)
{
    memset(d, 0, sizeof(*d));
    d->cmd_type = cmd_type;
    d->transport = *transport;
    d->cmd = cmd;
    d->model = model;
    d->on_result = on_result;
    d->on_result_ctx = on_result_ctx;
    d->due_ms = 0; /* due immediately -- the boot/reconnect seed run */
    d->phase = ATS_DIAG_PHASE_IDLE;
}

/* CMD 0x72 reply layout, the design notes / ats_monitor.py's own
 * read_supply()/read_zone_resistances(): a leading marker byte, then one
 * byte per zone (EOL kOhm, positional -- zone NUMBER == position, 1-based,
 * the same assumption an earlier Python client already makes and real
 * captures already confirm), then 4 trailing bytes: [voltage_count,
 * current_count, 2 undecoded]. Requires at least 5 bytes total (marker +
 * the 4-byte tail); fewer means nothing usable, same "skip, don't crash"
 * tolerance as an unprogrammed poll slot. */
static void apply_supply_eol_reply(ats_panel_diag_t *d, const ats_frame_t *frame, int64_t now_ms)
{
    if (frame->len < 5) {
        return;
    }
    const uint8_t *raw = frame->payload;
    unsigned raw_len = frame->len;
    const uint8_t *tail = &raw[raw_len - 4];

    /* SUPPLY_MV_PER_COUNT = 15000/255, SUPPLY_MA_PER_COUNT = 26/3 --
     * ats_monitor.py's own fitted constants. Plain
     * double arithmetic, no libm call, to keep the host test build's plain
     * `cc` link simple. */
    double mv = (double)tail[0] * 15000.0 / 255.0;
    double ma = (double)tail[1] * 26.0 / 3.0;
    d->supply_mv = (int32_t)(mv + 0.5);
    d->supply_ma = (int32_t)(ma + 0.5);
    d->supply_ok = true;
    ats_model_set_supply(d->model, d->supply_mv, d->supply_ma);

    unsigned value_count = (raw_len >= 5) ? (raw_len - 5) : 0;
    for (unsigned i = 0; i < value_count; i++) {
        float kohm = ((float)raw[1 + i] - ATS_DIAG_EOL_OFFSET) / 10.0f;
        ats_model_set_zone_eol(d->model, (uint16_t)(i + 1), kohm, now_ms);
    }
}

/* CMD 0x65 (DGP)/0x63 (RAS) reply layout, the design notes /
 * ats_monitor.py's read_device_status(): a leading start-index byte, then
 * `stride` bytes per device (3 for DGP, 1 for RAS) -- in both, the FIRST
 * byte of each group is 0x01 = present. Capped at ATS_DIAG_MAX_DEVICES,
 * matching the `01 10` request range. */
static void apply_presence_reply(const ats_frame_t *frame, unsigned stride,
                                  bool *present_out, unsigned *count_out)
{
    if (frame->len < 1) {
        *count_out = 0;
        return;
    }
    const uint8_t *body = &frame->payload[1];
    unsigned body_len = frame->len - 1;
    unsigned n = body_len / stride;
    if (n > ATS_DIAG_MAX_DEVICES) {
        n = ATS_DIAG_MAX_DEVICES;
    }
    for (unsigned i = 0; i < n; i++) {
        present_out[i] = (body[i * stride] == 0x01);
    }
    *count_out = n;
}

/* DGP status record byte 1 (index 1 of the 3-byte record -- the byte right
 * after the presence byte), bit 0, Confirmed
 * 2026-08-28: `0x00` on every device with a battery fitted (2/2 reproduced
 * plus one independent historical zero from a third panel), `0x01` uniquely
 * on a device with no battery, mains ruled out as a confound (both panels in
 * the capture had a live, nonzero supply current). the design notes have the
 * full transcripts.
 *
 * This is the poll-based recovery path `dgp_battery_missing` never had
 * before -- same authority the zone status poll already holds over the zone
 * alarm latch ("only 0x63 may clear a latched alarm").
 * Sets the model directly and authoritatively, unlike main.c's
 * on_diag_result(), which only ENSURES the other four DGP fault families
 * exist (create-if-absent, never overwriting `.active`) because there is no
 * confirmed decode to read their real state from yet.
 *
 * Only bit 0 is claimed -- the rest of byte 1, and all of byte 2, stay
 * undecoded (two samples never moved any other bit). DGP only: RAS's status
 * reply has no trailing bytes at all (stride 1), so this is never called for
 * it. */
static void apply_dgp_battery_missing(ats_panel_diag_t *d, const ats_frame_t *frame, int64_t now_ms)
{
    if (frame->len < 1) {
        return;
    }
    const uint8_t *body = &frame->payload[1];
    unsigned body_len = frame->len - 1;
    unsigned n = body_len / 3;
    if (n > ATS_DIAG_MAX_DEVICES) {
        n = ATS_DIAG_MAX_DEVICES;
    }
    for (unsigned i = 0; i < n; i++) {
        if (!d->dgp_present[i]) {
            continue; /* nothing to report a battery for on a device that isn't there */
        }
        bool missing = (body[i * 3 + 1] & 0x01) != 0;
        ats_model_set_fault(d->model, ATS_FAULT_FAMILY_DGP_BATTERY_MISSING, (uint8_t)(i + 1), missing, now_ms);
    }
}

void ats_panel_diag_on_frame(ats_panel_diag_t *d, const ats_frame_t *frame, int64_t now_ms)
{
    if (!d->awaiting_response) {
        return;
    }
    if (!ats_panel_cmd_matches(d->cmd, frame->seq)) {
        return;
    }

    if (d->phase == ATS_DIAG_PHASE_SUPPLY_EOL && frame->is_long && frame->cmd == 0x72) {
        apply_supply_eol_reply(d, frame, now_ms);
        ats_panel_cmd_release(d->cmd);
        d->awaiting_response = false;
        start_phase(d, ATS_DIAG_PHASE_DGP_PRESENCE, now_ms);
        return;
    }

    if (d->phase == ATS_DIAG_PHASE_DGP_PRESENCE && frame->is_long && frame->cmd == 0x65) {
        apply_presence_reply(frame, 3, d->dgp_present, &d->dgp_count);
        apply_dgp_battery_missing(d, frame, now_ms);
        ats_panel_cmd_release(d->cmd);
        d->awaiting_response = false;
        start_phase(d, ATS_DIAG_PHASE_RAS_PRESENCE, now_ms);
        return;
    }

    if (d->phase == ATS_DIAG_PHASE_RAS_PRESENCE && frame->is_long && frame->cmd == 0x63) {
        apply_presence_reply(frame, 1, d->ras_present, &d->ras_count);
        ats_panel_cmd_release(d->cmd);
        d->awaiting_response = false;
        finish_run(d, now_ms);
        return;
    }

    /* Not our answer -- ignore without disturbing the claim,
 * same discipline as every other panel/ module. */
}

void ats_panel_diag_on_timeout(ats_panel_diag_t *d, int64_t now_ms)
{
    d->awaiting_response = false;
    d->req_attempt++;
    if (d->req_attempt < ATS_DIAG_MAX_ATTEMPTS) {
        arm_send(d, now_ms); /* retry the same phase */
        return;
    }

    /* Exhausted -- that phase's data stays absent, same "an unanswered
     * request does not poison the session" tolerance panel_poll.c applies
     * to one bad zone chunk. Move on. */
    switch (d->phase) {
    case ATS_DIAG_PHASE_SUPPLY_EOL:
        start_phase(d, ATS_DIAG_PHASE_DGP_PRESENCE, now_ms);
        break;
    case ATS_DIAG_PHASE_DGP_PRESENCE:
        start_phase(d, ATS_DIAG_PHASE_RAS_PRESENCE, now_ms);
        break;
    case ATS_DIAG_PHASE_RAS_PRESENCE:
    case ATS_DIAG_PHASE_IDLE:
    default:
        finish_run(d, now_ms);
        break;
    }
}

void ats_panel_diag_tick(ats_panel_diag_t *d, int64_t now_ms)
{
    if (d->pending_send) {
        if (now_ms < d->pending_until_ms) {
            return;
        }
        d->pending_send = false;
        switch (d->phase) {
        case ATS_DIAG_PHASE_SUPPLY_EOL:   send_supply_eol(d, now_ms); break;
        case ATS_DIAG_PHASE_DGP_PRESENCE: send_dgp_presence(d, now_ms); break;
        case ATS_DIAG_PHASE_RAS_PRESENCE: send_ras_presence(d, now_ms); break;
        case ATS_DIAG_PHASE_IDLE:         break;
        }
        return;
    }

    if (d->awaiting_response) {
        return; /* on_frame()/on_timeout() drive what's next */
    }

    if (ats_panel_cmd_is_busy(d->cmd)) {
        return; /* something else (events, control, poll, clock) owns the slot */
    }

    if (now_ms < d->due_ms) {
        return;
    }

    d->supply_ok = false;
    d->supply_mv = 0;
    d->supply_ma = 0;
    d->dgp_count = 0;
    d->ras_count = 0;
    start_phase(d, ATS_DIAG_PHASE_SUPPLY_EOL, now_ms);
}
