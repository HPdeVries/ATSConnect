/* "Panel status" plan, 2026-08-28: panel_diag.c's own protocol logic,
 * driven with synthetic ats_frame_t responses -- same style as
 * test_panel_clock.c/test_panel_poll.c (framing itself is covered
 * elsewhere).
 *
 * Covers: the three-phase SUPPLY_EOL -> DGP_PRESENCE -> RAS_PRESENCE
 * sequence, the supply mV/mA and per-zone EOL decode (matching
 * ats_monitor.py's own fitted constants), the DGP/RAS presence decode
 * (leading start-index byte skipped, stride 3 vs 1), one phase's 3-attempt
 * timeout skipping to the next rather than aborting the whole run, and the
 * queue-busy-elsewhere / one-shot-per-trigger scheduling rules.
 */

#include <string.h>

#include "ats_frame.h"
#include "fault_vocab.h"
#include "panel_diag.h"
#include "panel_model.h"
#include "test_util.h"

typedef struct {
    unsigned count;
    uint8_t  last[ATS_MAX_FRAME_LEN];
    size_t   last_len;
} send_log_t;

static void stub_write(void *ctx, const uint8_t *buf, size_t len)
{
    send_log_t *log = (send_log_t *)ctx;
    log->count++;
    size_t n = (len < sizeof(log->last)) ? len : sizeof(log->last);
    memcpy(log->last, buf, n);
    log->last_len = n;
}

typedef struct {
    unsigned count;
    bool     last_supply_ok;
    int32_t  last_supply_mv;
    int32_t  last_supply_ma;
    bool     last_dgp_present[ATS_DIAG_MAX_DEVICES];
    unsigned last_dgp_count;
    bool     last_ras_present[ATS_DIAG_MAX_DEVICES];
    unsigned last_ras_count;
} result_log_t;

static void capture_result(void *ctx, bool supply_ok, int32_t supply_mv, int32_t supply_ma,
                            const bool *dgp_present, unsigned dgp_count,
                            const bool *ras_present, unsigned ras_count)
{
    result_log_t *log = (result_log_t *)ctx;
    log->count++;
    log->last_supply_ok = supply_ok;
    log->last_supply_mv = supply_mv;
    log->last_supply_ma = supply_ma;
    memcpy(log->last_dgp_present, dgp_present, dgp_count * sizeof(bool));
    log->last_dgp_count = dgp_count;
    memcpy(log->last_ras_present, ras_present, ras_count * sizeof(bool));
    log->last_ras_count = ras_count;
}

static void setup(ats_panel_diag_t *d, ats_panel_cmd_t *cmd, ats_panel_model_t *model,
                   send_log_t *log, result_log_t *result)
{
    ats_panel_cmd_init(cmd);
    ats_model_init(model);
    memset(log, 0, sizeof(*log));
    memset(result, 0, sizeof(*result));
    ats_panel_transport_t transport = { .ctx = log, .write = stub_write };
    ats_panel_diag_init(d, 0x60, &transport, cmd, model, capture_result, result);
}

/* Mirrors panel_session.c's READY-tick timeout routing for this module alone. */
static void tick_with_timeout_routing(ats_panel_diag_t *d, int64_t now_ms)
{
    bool owned = ats_panel_diag_is_waiting(d);
    if (ats_panel_cmd_check_timeout(d->cmd, now_ms) && owned) {
        ats_panel_diag_on_timeout(d, now_ms);
    }
    ats_panel_diag_tick(d, now_ms);
}

static int64_t run_until_send(ats_panel_diag_t *d, send_log_t *log, int64_t t, int64_t step, int64_t max_ms)
{
    unsigned start_count = log->count;
    int64_t elapsed = 0;
    while (log->count == start_count && elapsed < max_ms) {
        t += step;
        elapsed += step;
        ats_panel_diag_tick(d, t);
    }
    return t;
}

static void feed_long(ats_panel_diag_t *d, uint8_t cmd, const uint8_t *payload, size_t len, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = true;
    f.seq = 0;
    f.cmd = cmd;
    f.len = (uint8_t)len;
    if (len > 0) {
        memcpy(f.payload, payload, len);
    }
    ats_panel_diag_on_frame(d, &f, now_ms);
}

static void test_full_run_happy_path(void)
{
    ats_panel_diag_t d;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    result_log_t result;
    setup(&d, &cmd, &model, &log, &result);
    ats_model_put_zone_config(&model, 1, "Front door", 0x0D, 0x0001, false);

    int64_t t = run_until_send(&d, &log, 0, 200, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[3], 0x25); /* CMD -- generic table read */
    EXPECT_EQ_U(log.last[4], 1);    /* LEN */
    EXPECT_EQ_U(log.last[5], 0x72); /* TABLE selector -- supply + EOL */

    /* marker byte, one zone (kOhm byte 130 -> 4.7), then [voltage=228,
     * current=100, undecoded, undecoded]. */
    uint8_t supply_reply[] = { 0x00, 130, 228, 100, 0x00, 0x00 };
    feed_long(&d, 0x72, supply_reply, sizeof(supply_reply), t);

    const ats_model_zone_t *z = ats_model_find_zone(&model, 1);
    EXPECT(z != NULL);
    EXPECT(z->eol_known);
    EXPECT(z->eol_kohm > 4.69f && z->eol_kohm < 4.71f);
    EXPECT(model.supply_known);
    EXPECT_EQ_U((unsigned)model.supply_mv, 13412u); /* 228 * 15000/255, rounded */
    EXPECT_EQ_U((unsigned)model.supply_ma, 867u);   /* 100 * 26/3, rounded */

    t = run_until_send(&d, &log, t, 200, 2000);
    EXPECT_EQ_U(log.count, 2);
    EXPECT_EQ_U(log.last[3], 0x64); /* CMD -- DGP presence */
    EXPECT_EQ_U(log.last[5], 0x01); /* payload: start=1 */
    EXPECT_EQ_U(log.last[6], 0x10); /* payload: end=16 */

    /* start-index byte, then 3 devices x 3-byte stride: present, absent, present. */
    uint8_t dgp_reply[] = { 0x01, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x01, 0x00, 0x00 };
    feed_long(&d, 0x65, dgp_reply, sizeof(dgp_reply), t);

    t = run_until_send(&d, &log, t, 200, 2000);
    EXPECT_EQ_U(log.count, 3);
    EXPECT_EQ_U(log.last[3], 0x62); /* CMD -- RAS presence */

    /* start-index byte, then 2 devices x 1-byte stride: present, absent. */
    uint8_t ras_reply[] = { 0x01, 0x01, 0x00 };
    feed_long(&d, 0x63, ras_reply, sizeof(ras_reply), t);

    EXPECT_EQ_U(result.count, 1);
    EXPECT(result.last_supply_ok);
    EXPECT_EQ_U((unsigned)result.last_supply_mv, 13412u);
    EXPECT_EQ_U((unsigned)result.last_supply_ma, 867u);
    EXPECT_EQ_U(result.last_dgp_count, 3);
    EXPECT(result.last_dgp_present[0]);
    EXPECT(!result.last_dgp_present[1]);
    EXPECT(result.last_dgp_present[2]);
    EXPECT_EQ_U(result.last_ras_count, 2);
    EXPECT(result.last_ras_present[0]);
    EXPECT(!result.last_ras_present[1]);

    /* One-shot per trigger: no further sends without an explicit retrigger. */
    for (int64_t tt = t; tt <= t + 60000; tt += 1000) {
        ats_panel_diag_tick(&d, tt);
    }
    EXPECT_EQ_U(log.count, 3);
}

/* Confirmed 2026-08-28: DGP status record byte 1 bit 0 =
 * dgp_battery_missing, decoded and set directly/authoritatively -- the
 * poll-based recovery path this fault never had before. Two-panel
 * differential capture ("DGP status byte 1, bit 0"):
 * 0x00 = battery fitted, 0x01 = missing, mains ruled out as a confound. */
static void test_dgp_battery_missing_decode(void)
{
    ats_panel_diag_t d;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    result_log_t result;
    setup(&d, &cmd, &model, &log, &result);

    int64_t t = run_until_send(&d, &log, 0, 200, 2000);
    feed_long(&d, 0x72, (uint8_t[]){ 0x00, 0x00, 0x00 }, 3, t); /* no zones, no supply -- irrelevant here */
    t = run_until_send(&d, &log, t, 200, 2000);

    /* start-index byte, then 3 devices: device 1 present + battery OK,
     * device 2 present + battery MISSING, device 3 absent (must be left
     * untouched -- nothing to report a battery for on a device that isn't
     * there). */
    uint8_t dgp_reply[] = {
        0x01,
        0x01, 0x00, 0x00, /* device 1: present, byte1=0x00 -- battery fitted */
        0x01, 0x01, 0x00, /* device 2: present, byte1=0x01 -- battery missing */
        0x02, 0x00, 0x00, /* device 3: absent */
    };
    feed_long(&d, 0x65, dgp_reply, sizeof(dgp_reply), t);

    ats_model_fault_t *f1 = ats_model_find_fault(&model, ATS_FAULT_FAMILY_DGP_BATTERY_MISSING, 1);
    ats_model_fault_t *f2 = ats_model_find_fault(&model, ATS_FAULT_FAMILY_DGP_BATTERY_MISSING, 2);
    ats_model_fault_t *f3 = ats_model_find_fault(&model, ATS_FAULT_FAMILY_DGP_BATTERY_MISSING, 3);
    EXPECT(f1 != NULL);
    EXPECT(!f1->active);
    EXPECT(f2 != NULL);
    EXPECT(f2->active);
    EXPECT(f3 == NULL); /* absent device -- no entry created */
}

static void test_phase_timeout_skips_to_next_phase(void)
{
    ats_panel_diag_t d;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    result_log_t result;
    setup(&d, &cmd, &model, &log, &result);

    int64_t t = run_until_send(&d, &log, 0, 200, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[5], 0x72);

    /* SUPPLY_EOL never answers -- 3 attempts, then DGP_PRESENCE starts
     * without this run ever calling back early. */
    int64_t elapsed = 0;
    while (log.count < 4 && elapsed < 30000) {
        t += 200;
        elapsed += 200;
        tick_with_timeout_routing(&d, t);
    }
    EXPECT_EQ_U(log.count, 4); /* 3 supply attempts + the DGP request */
    EXPECT_EQ_U(log.last[3], 0x64);
    EXPECT_EQ_U(result.count, 0);
    EXPECT(!model.supply_known);
}

static void test_trigger_now_reruns_after_completion(void)
{
    ats_panel_diag_t d;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    result_log_t result;
    setup(&d, &cmd, &model, &log, &result);

    int64_t t = run_until_send(&d, &log, 0, 200, 2000);
    feed_long(&d, 0x72, (uint8_t[]){ 0x00, 130, 228, 100, 0x00, 0x00 }, 6, t);
    t = run_until_send(&d, &log, t, 200, 2000);
    feed_long(&d, 0x65, (uint8_t[]){ 0x01 }, 1, t);
    t = run_until_send(&d, &log, t, 200, 2000);
    feed_long(&d, 0x63, (uint8_t[]){ 0x01 }, 1, t);
    EXPECT_EQ_U(result.count, 1);
    EXPECT_EQ_U(log.count, 3);

    for (int64_t tt = t; tt <= t + 10000; tt += 1000) {
        ats_panel_diag_tick(&d, tt);
    }
    EXPECT_EQ_U(log.count, 3); /* still nothing -- not due */

    ats_panel_diag_trigger_now(&d);
    t = run_until_send(&d, &log, t, 200, 2000);
    EXPECT_EQ_U(log.count, 4);
    EXPECT_EQ_U(log.last[5], 0x72); /* a fresh run starts from SUPPLY_EOL again */
}

static void test_does_not_send_while_queue_busy_elsewhere(void)
{
    ats_panel_diag_t d;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    result_log_t result;
    setup(&d, &cmd, &model, &log, &result);

    ats_panel_cmd_claim(&cmd, 0, 0, 5000); /* something else owns the slot */
    for (int64_t t = 0; t <= 2000; t += 200) {
        ats_panel_diag_tick(&d, t);
    }
    EXPECT_EQ_U(log.count, 0);

    ats_panel_cmd_release(&cmd);
    run_until_send(&d, &log, 2000, 200, 2000);
    EXPECT_EQ_U(log.count, 1);
}

int main(void)
{
    test_full_run_happy_path();
    test_dgp_battery_missing_decode();
    test_phase_timeout_skips_to_next_phase();
    test_trigger_now_reruns_after_completion();
    test_does_not_send_while_queue_busy_elsewhere();
    return test_summary("test_panel_diag");
}
