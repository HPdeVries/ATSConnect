/* panel_poll.c's own protocol logic, driven with
 * synthetic ats_frame_t responses -- same style as test_panel_discovery.c
 * and test_panel_events.c, for the same reason (framing is already covered
 * elsewhere). Covers: the zone-range chunking,
 * per-area sequential status reads, the seed-once-vs-periodic
 * scheduling rule, and per-request timeout/skip.
 *
 * Zone/area fixtures are a real panel layout,
 * the same numbers test_panel_discovery.c/test_panel_events.c
 * use, so all three files agree on what "a real installation" looks like.
 */

#include <string.h>

#include "ats_frame.h"
#include "panel_poll.h"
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

static int64_t run_until_send(ats_panel_poll_t *p, send_log_t *log, int64_t t, int64_t step, int64_t max_ms)
{
    unsigned start_count = log->count;
    int64_t elapsed = 0;
    while (log->count == start_count && elapsed < max_ms) {
        t += step;
        elapsed += step;
        ats_panel_poll_tick(p, t);
    }
    return t;
}

/* Mirrors panel_session.c's READY-tick dispatch for this module alone. */
static void tick_with_timeout_routing(ats_panel_poll_t *p, int64_t now_ms)
{
    bool owned = ats_panel_poll_is_waiting(p);
    if (ats_panel_cmd_check_timeout(p->cmd, now_ms) && owned) {
        ats_panel_poll_on_timeout(p, now_ms);
    }
    ats_panel_poll_tick(p, now_ms);
}

static void feed_zone_status(ats_panel_poll_t *p, uint16_t start, const uint8_t *statuses,
                              unsigned count, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = true;
    f.seq = 0;
    f.cmd = 0x0A;
    f.payload[0] = (uint8_t)(start & 0xFF);
    f.payload[1] = (uint8_t)(start >> 8);
    memcpy(&f.payload[2], statuses, count);
    f.len = (uint8_t)(2 + count);
    ats_panel_poll_on_frame(p, &f, now_ms);
}

static void feed_area_status(ats_panel_poll_t *p, uint8_t area, uint8_t status, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = true;
    f.seq = 0;
    f.cmd = 0x61;
    f.payload[0] = area;
    f.payload[1] = status;
    f.len = 2;
    ats_panel_poll_on_frame(p, &f, now_ms);
}

static void feed_output_status(ats_panel_poll_t *p, uint8_t output, uint8_t status, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = true;
    f.seq = 0;
    f.cmd = 0x67;
    f.payload[0] = output;
    f.payload[1] = 0; /* RESERVED */
    f.payload[2] = status;
    f.len = 3;
    ats_panel_poll_on_frame(p, &f, now_ms);
}

static void populate_example_zones(ats_panel_model_t *m)
{
    ats_model_put_zone_config(m, 1, "Hall Closet", 0x0D, 0x0001, false);
    ats_model_put_zone_config(m, 2, "Living Room", 0x02, 0x0001, false);
    ats_model_put_zone_config(m, 3, "Kitchen", 0x02, 0x0001, false);
    ats_model_put_zone_config(m, 17, "Front Door", 0x0D, 0x0001, false);
    ats_model_put_zone_config(m, 18, "Garage", 0x02, 0x0001, false);
    ats_model_put_zone_config(m, 33, "Overloop", 0x0D, 0x0002, false);
    ats_model_put_zone_config(m, 34, "Fire Attic", 0x43, 0x0000, false);
}

static void populate_example_areas(ats_panel_model_t *m)
{
    ats_model_put_area_config(m, 1, "Ground Floor");
    ats_model_put_area_config(m, 2, "Verdieping");
}

typedef struct {
    unsigned count;
    ats_poll_kind_t last_kind;
    uint16_t last_number;
    uint8_t  last_status;
} result_log_t;

static void capture_result(void *ctx, ats_poll_kind_t kind, uint16_t number, uint8_t status_byte)
{
    result_log_t *log = (result_log_t *)ctx;
    log->count++;
    log->last_kind = kind;
    log->last_number = number;
    log->last_status = status_byte;
}

static void setup_cb_full(ats_panel_poll_t *p, ats_panel_cmd_t *cmd, ats_panel_model_t *model, send_log_t *log,
                           uint16_t zone_interval_s, uint16_t area_interval_s, uint16_t output_interval_s,
                           ats_panel_poll_cb_t cb, void *cb_ctx)
{
    ats_panel_cmd_init(cmd);
    ats_model_init(model);
    memset(log, 0, sizeof(*log));
    ats_panel_transport_t transport = { .ctx = log, .write = stub_write };
    ats_panel_poll_init(p, 0x60, &transport, cmd, model, zone_interval_s, area_interval_s, output_interval_s,
                         cb, cb_ctx);
}

static void setup_cb(ats_panel_poll_t *p, ats_panel_cmd_t *cmd, ats_panel_model_t *model, send_log_t *log,
                      uint16_t zone_interval_s, uint16_t area_interval_s,
                      ats_panel_poll_cb_t cb, void *cb_ctx)
{
    setup_cb_full(p, cmd, model, log, zone_interval_s, area_interval_s, 0, cb, cb_ctx);
}

static void setup(ats_panel_poll_t *p, ats_panel_cmd_t *cmd, ats_panel_model_t *model, send_log_t *log,
                   uint16_t zone_interval_s, uint16_t area_interval_s)
{
    setup_cb(p, cmd, model, log, zone_interval_s, area_interval_s, NULL, NULL);
}

static void test_zone_seed_single_chunk_then_areas(void)
{
    ats_panel_poll_t p;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&p, &cmd, &model, &log, 0, 0);
    populate_example_zones(&model);
    populate_example_areas(&model);

    int64_t t = 0;
    t = run_until_send(&p, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[3], 0x09); /* CMD */
    EXPECT_EQ_U(log.last[4], 4);    /* LEN */
    EXPECT_EQ_U(log.last[5], 1);    /* START_LO -- lowest zone number, 1 */
    EXPECT_EQ_U(log.last[6], 0);    /* START_HI */
    EXPECT_EQ_U(log.last[7], 34);   /* END_LO -- highest zone number, 34 */
    EXPECT_EQ_U(log.last[8], 0);    /* END_HI */

    /* 34 status bytes, zones 1..34: zone 1 closed, zone 2 open, zone 33
     * tampered, everything else (including the unprogrammed gaps) "not
     * programmed". */
    uint8_t statuses[34];
    memset(statuses, 0x23, sizeof(statuses));
    statuses[1 - 1] = 0x63;
    statuses[2 - 1] = 0x43;
    statuses[33 - 1] = 0x21;
    feed_zone_status(&p, 1, statuses, sizeof(statuses), t);

    ats_model_zone_t *z1 = ats_model_find_zone(&model, 1);
    ats_model_zone_t *z2 = ats_model_find_zone(&model, 2);
    ats_model_zone_t *z33 = ats_model_find_zone(&model, 33);
    EXPECT(z1 && !z1->open && !z1->tamper);
    EXPECT(z2 && z2->open);
    EXPECT(z33 && z33->tamper);

    /* Zone cycle complete, seed-once (interval 0) means never due again. */
    EXPECT_EQ_U(p.activity, ATS_POLL_ACT_NONE);
    EXPECT(p.zone_due_ms == INT64_MAX);

    /* Areas were also due at init -- the zone cycle finishing must have
     * started the area cycle automatically, one request per area. */
    t = run_until_send(&p, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 2);
    EXPECT_EQ_U(log.last[3], 0x60);
    EXPECT_EQ_U(log.last[5], 1); /* area 1 first */

    feed_area_status(&p, 1, 0x00, t); /* disarmed */
    ats_model_area_t *a1 = ats_model_find_area(&model, 1);
    EXPECT(a1 && !a1->armed);

    t = run_until_send(&p, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 3);
    EXPECT_EQ_U(log.last[5], 2); /* area 2 next */

    feed_area_status(&p, 2, 0x80, t); /* armed */
    ats_model_area_t *a2 = ats_model_find_area(&model, 2);
    EXPECT(a2 && a2->armed);

    EXPECT_EQ_U(p.activity, ATS_POLL_ACT_NONE);
    EXPECT(p.area_due_ms == INT64_MAX);
}

static void test_zone_multi_chunk_paging(void)
{
    ats_panel_poll_t p;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&p, &cmd, &model, &log, 0, 0);
    ats_model_put_zone_config(&model, 1, "z1", 0, 0, false);
    ats_model_put_zone_config(&model, 150, "z150", 0, 0, false);
    /* No areas -- the area cycle must complete instantly (no zones/areas
     * to hide the zone-chunking behaviour behind). */

    int64_t t = 0;
    t = run_until_send(&p, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[5], 1);   /* START_LO */
    EXPECT_EQ_U(log.last[6], 0);   /* START_HI */
    EXPECT_EQ_U(log.last[7], 64);  /* END_LO -- chunk span caps at 64 zones */
    EXPECT_EQ_U(log.last[8], 0);   /* END_HI */

    uint8_t chunk1[64];
    memset(chunk1, 0x23, sizeof(chunk1));
    chunk1[0] = 0x63; /* zone 1 */
    feed_zone_status(&p, 1, chunk1, sizeof(chunk1), t);

    t = run_until_send(&p, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 2);
    EXPECT_EQ_U(log.last[5], 65); /* second chunk starts right after the first */
    EXPECT_EQ_U(log.last[6], 0);
    EXPECT_EQ_U(log.last[7], 128); /* third chunk still needed -- 150 is out of range */
    EXPECT_EQ_U(log.last[8], 0);

    uint8_t chunk2[64];
    memset(chunk2, 0x23, sizeof(chunk2));
    feed_zone_status(&p, 65, chunk2, sizeof(chunk2), t);

    t = run_until_send(&p, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 3);
    EXPECT_EQ_U(log.last[5], 129); /* third chunk starts right after the second */
    EXPECT_EQ_U(log.last[6], 0);
    EXPECT_EQ_U(log.last[7], 150); /* clamped to the actual highest zone, not 192 */
    EXPECT_EQ_U(log.last[8], 0);

    uint8_t chunk3[22];
    memset(chunk3, 0x23, sizeof(chunk3));
    chunk3[150 - 129] = 0x43; /* zone 150, open */
    feed_zone_status(&p, 129, chunk3, sizeof(chunk3), t);

    ats_model_zone_t *z150 = ats_model_find_zone(&model, 150);
    EXPECT(z150 && z150->open);
    EXPECT_EQ_U(p.activity, ATS_POLL_ACT_NONE);
}

static void test_periodic_reschedule(void)
{
    ats_panel_poll_t p;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&p, &cmd, &model, &log, 10, 0); /* zones every 10s; areas seed-once */
    ats_model_put_zone_config(&model, 1, "z1", 0, 0, false);

    int64_t t = 0;
    t = run_until_send(&p, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 1);
    uint8_t status = 0x63;
    feed_zone_status(&p, 1, &status, 1, t);
    EXPECT(p.zone_due_ms != INT64_MAX); /* periodic -- must be scheduled, not "never again" */

    /* Nothing more for a while (well under the 10s interval). */
    int64_t before_count = log.count;
    for (int i = 0; i < 20; i++) {
        t += 200;
        ats_panel_poll_tick(&p, t);
    }
    EXPECT_EQ_U(log.count, before_count);

    /* Past the 10s interval, the next zone cycle must fire on its own. */
    t = run_until_send(&p, &log, t, 200, 15000);
    EXPECT_EQ_U(log.count, before_count + 1);
    EXPECT_EQ_U(log.last[3], 0x09);
}

static void test_area_timeout_skips_and_continues(void)
{
    ats_panel_poll_t p;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&p, &cmd, &model, &log, 0, 0);
    populate_example_areas(&model); /* no zones -- zone cycle completes instantly */

    int64_t t = 0;
    t = run_until_send(&p, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[5], 1); /* area 1 */

    /* Area 1 never answers -- 3 attempts (3 sends: the original plus 2
     * retries), then move on rather than stall the whole cycle 
     * ("an unanswered request does NOT always poison the
     * session"). That's a 4th send, area 2's first attempt, before
     * log.last[5] finally reads 2. */
    int64_t elapsed = 0;
    while (log.last[5] != 2 && elapsed < 30000) {
        t += 200;
        elapsed += 200;
        tick_with_timeout_routing(&p, t);
    }
    EXPECT_EQ_U(log.count, 4);
    EXPECT_EQ_U(log.last[5], 2); /* moved on to area 2 */
    EXPECT(elapsed >= 3 * 5000); /* proves the 3 retries actually happened */

    ats_model_area_t *a1 = ats_model_find_area(&model, 1);
    EXPECT(a1 && !a1->armed); /* untouched -- still its zeroed default, not corrupted */

    feed_area_status(&p, 2, 0x80, t);
    ats_model_area_t *a2 = ats_model_find_area(&model, 2);
    EXPECT(a2 && a2->armed);
    EXPECT_EQ_U(p.activity, ATS_POLL_ACT_NONE);
}

static void test_no_zones_or_areas_completes_instantly(void)
{
    /* An installation discovery hasn't populated yet (or genuinely has
     * none) -- both cycles must complete without ever touching the
     * transport, not hang waiting for something that will never be sent. */
    ats_panel_poll_t p;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&p, &cmd, &model, &log, 0, 0);

    for (int64_t t = 0; t <= 1000; t += 100) {
        ats_panel_poll_tick(&p, t);
    }
    EXPECT_EQ_U(log.count, 0);
    EXPECT_EQ_U(p.activity, ATS_POLL_ACT_NONE);
    EXPECT(p.zone_due_ms == INT64_MAX);
    EXPECT(p.area_due_ms == INT64_MAX);
}

static void test_on_result_callback_fires_for_known_entries_only(void)
{
    ats_panel_poll_t p;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    result_log_t results = { 0 };
    setup_cb(&p, &cmd, &model, &log, 0, 0, capture_result, &results);
    ats_model_put_zone_config(&model, 1, "z1", 0, 0, false);

    int64_t t = 0;
    t = run_until_send(&p, &log, t, 50, 2000);

    /* Range covers zones 1-1 (only zone known), but feed 3 status bytes as
     * if the panel answered a wider range than requested -- shouldn't
     * happen in practice, but confirms the callback only fires for the
     * entry actually found in the model, not for every byte received. */
    uint8_t statuses[3] = { 0x63, 0x23, 0x23 };
    feed_zone_status(&p, 1, statuses, sizeof(statuses), t);

    EXPECT_EQ_U(results.count, 1);
    EXPECT(results.last_kind == ATS_POLL_KIND_ZONE);
    EXPECT_EQ_U(results.last_number, 1);
    EXPECT_EQ_U(results.last_status, 0x63);
}

/* ---- output status polling ---------------------------------------- */

static void test_output_seed_poll_walks_configured_list(void)
{
    /* Config-driven, not panel-discovered (this module's own header
     * comment) -- outputs only exist in the model because the caller
     * (panel_session.c, in real firmware) put them there. */
    ats_panel_poll_t p;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    result_log_t results = { 0 };
    setup_cb_full(&p, &cmd, &model, &log, 0, 0, 0, capture_result, &results);
    ats_model_put_output_config(&model, 3);
    ats_model_put_output_config(&model, 17);

    int64_t t = 0;
    t = run_until_send(&p, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[3], 0x66); /* CMD -- output status request */
    EXPECT_EQ_U(log.last[4], 4);    /* LEN */
    EXPECT_EQ_U(log.last[5], 3);    /* OUT_LO -- output 3, the first configured */
    EXPECT_EQ_U(log.last[7], 3);    /* OUT_LO again -- start == end */

    feed_output_status(&p, 3, 0x01, t); /* Active, non-inverted */
    EXPECT_EQ_U(results.count, 1);
    EXPECT(results.last_kind == ATS_POLL_KIND_OUTPUT);
    EXPECT_EQ_U(results.last_number, 3);
    EXPECT(ats_model_find_output(&model, 3)->active);

    t = run_until_send(&p, &log, t, 50, 2000);
    EXPECT_EQ_U(log.last[5], 17); /* second (and last) configured output */
    feed_output_status(&p, 17, 0x00, t); /* Normal */
    EXPECT_EQ_U(results.count, 2);
    EXPECT_EQ_U(results.last_number, 17);
    EXPECT(!ats_model_find_output(&model, 17)->active);

    /* Cycle complete -- seed-once (output_interval_s == 0), never reschedules. */
    for (int64_t t2 = t; t2 <= t + 1000; t2 += 100) {
        ats_panel_poll_tick(&p, t2);
    }
    EXPECT_EQ_U(log.count, 2);
    EXPECT(p.output_due_ms == INT64_MAX);
}

static void test_output_poll_reschedules_on_interval(void)
{
    ats_panel_poll_t p;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup_cb_full(&p, &cmd, &model, &log, 0, 0, 30, NULL, NULL);
    ats_model_put_output_config(&model, 1);

    int64_t t = run_until_send(&p, &log, 0, 50, 2000);
    feed_output_status(&p, 1, 0x01, t);
    EXPECT(p.output_due_ms == t + 30000);
}

static void test_output_status_classifies_inverted_pair_too(void)
{
    /* 0x02/0x03 (inverted) mean the same active/normal
     * pair as 0x01/0x00 (non-inverted) -- the model classifies by VALUE, not
     * by knowing which type a given output is (ats_model_apply_output_status()'s
     * own doc comment). */
    ats_panel_model_t model;
    ats_model_init(&model);
    ats_model_put_output_config(&model, 5);

    EXPECT(ats_model_apply_output_status(&model, 5, 0x02, 100)); /* inverted Active */
    EXPECT(ats_model_find_output(&model, 5)->active);

    EXPECT(ats_model_apply_output_status(&model, 5, 0x03, 200)); /* inverted Normal */
    EXPECT(!ats_model_find_output(&model, 5)->active);

    /* An unrecognized byte leaves `active` unchanged rather than guessing. */
    bool before = ats_model_find_output(&model, 5)->active;
    EXPECT(ats_model_apply_output_status(&model, 5, 0x7F, 300));
    EXPECT(ats_model_find_output(&model, 5)->active == before);
}

/* ---- unsettled-area follow poll ------------------------------- */

/* Drives the startup seed to completion so tests can begin from a settled,
 * idle poller: zones first (all normal), then every area. */
static int64_t settle_startup(ats_panel_poll_t *p, send_log_t *log,
                               ats_panel_model_t *m, int64_t t, uint8_t area_status)
{
    const uint8_t normal[] = { 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63 };
    t = run_until_send(p, log, t, 10, 5000);
    feed_zone_status(p, 1, normal, sizeof(normal), t);
    for (unsigned i = 0; i < m->area_count; i++) {
        t = run_until_send(p, log, t, 10, 5000);
        feed_area_status(p, m->areas[i].number, area_status, t);
    }
    return t;
}

static void test_follow_starts_when_an_area_is_unsettled(void)
{
    ats_panel_poll_t p; ats_panel_cmd_t cmd; ats_panel_model_t m; send_log_t log;
    setup(&p, &cmd, &m, &log, 0, 0);
    populate_example_zones(&m);
    populate_example_areas(&m);

    int64_t t = settle_startup(&p, &log, &m, 0, 0x00);
    EXPECT(!ats_panel_poll_is_following(&p));

    /* An arm event puts area 1 into the exit delay (model sets exit_time). */
    ats_model_set_area_armed(&m, 1, true, t);
    ats_panel_poll_tick(&p, t);
    EXPECT(ats_panel_poll_is_following(&p));
}

static void test_follow_polls_only_the_unsettled_area(void)
{
    ats_panel_poll_t p; ats_panel_cmd_t cmd; ats_panel_model_t m; send_log_t log;
    setup(&p, &cmd, &m, &log, 0, 0);
    populate_example_zones(&m);
    populate_example_areas(&m);
    int64_t t = settle_startup(&p, &log, &m, 0, 0x00);

    /* Area 2, not area 1, so a bug that always polls index 0 is caught. */
    ats_model_set_area_armed(&m, 2, true, t);
    unsigned before = log.count;
    t = run_until_send(&p, &log, t, 10, 5000);

    EXPECT_EQ_U(log.count, before + 1);      /* exactly one request */
    EXPECT_EQ_U(log.last[5], 2);             /* ...for area 2 */
}

static void test_follow_stops_when_the_exit_delay_ends(void)
{
    ats_panel_poll_t p; ats_panel_cmd_t cmd; ats_panel_model_t m; send_log_t log;
    setup(&p, &cmd, &m, &log, 0, 0);
    populate_example_zones(&m);
    populate_example_areas(&m);
    int64_t t = settle_startup(&p, &log, &m, 0, 0x00);

    ats_model_set_area_armed(&m, 1, true, t);
    t = run_until_send(&p, &log, t, 10, 5000);
    feed_area_status(&p, 1, 0x88, t);        /* still in the exit delay */
    EXPECT(ats_panel_poll_is_following(&p));

    t = run_until_send(&p, &log, t, 10, 20000);
    feed_area_status(&p, 1, 0x80, t);        /* expired: armed, bit 3 clear */
    EXPECT(!ats_panel_poll_is_following(&p));
    EXPECT(ats_model_find_area(&m, 1)->armed);
    EXPECT(!ats_model_find_area(&m, 1)->exit_time);
}

static void test_follow_gives_up_and_does_not_restart(void)
{
    /* The cap must actually end it. Because the re-arm in tick() is
     * state-driven, a give-up without the abandoned latch would be undone on
     * the very next tick -- this is the regression test for that. */
    ats_panel_poll_t p; ats_panel_cmd_t cmd; ats_panel_model_t m; send_log_t log;
    setup(&p, &cmd, &m, &log, 0, 0);
    populate_example_zones(&m);
    populate_example_areas(&m);
    int64_t t = settle_startup(&p, &log, &m, 0, 0x00);

    int64_t armed_at = t;
    ats_model_set_area_armed(&m, 1, true, t);
    ats_panel_poll_tick(&p, t);               /* arms the follow poll */
    EXPECT(ats_panel_poll_is_following(&p));

    /* Answer 0x88 forever: the area never settles. */
    for (int i = 0; i < 80 && ats_panel_poll_is_following(&p); i++) {
        t = run_until_send(&p, &log, t, 100, ATS_POLL_FOLLOW_SLOW_MS + 5000);
        feed_area_status(&p, 1, 0x88, t);
    }
    EXPECT(!ats_panel_poll_is_following(&p));
    EXPECT(t - armed_at >= ATS_POLL_FOLLOW_MAX_MS);  /* it ran for the whole cap */

    /* Still unsettled, but it must stay stopped. */
    unsigned after_giveup = log.count;
    for (int i = 0; i < 50; i++) {
        ats_panel_poll_tick(&p, t + i * 1000);
    }
    EXPECT(!ats_panel_poll_is_following(&p));
    EXPECT_EQ_U(log.count, after_giveup);
}

static void test_follow_stop_is_honoured_and_does_not_resume(void)
{
    /* the design's precedence rule: 16c's quiet window outranks the follow poll. */
    ats_panel_poll_t p; ats_panel_cmd_t cmd; ats_panel_model_t m; send_log_t log;
    setup(&p, &cmd, &m, &log, 0, 0);
    populate_example_zones(&m);
    populate_example_areas(&m);
    int64_t t = settle_startup(&p, &log, &m, 0, 0x00);

    ats_model_set_area_armed(&m, 1, true, t);
    ats_panel_poll_tick(&p, t);
    EXPECT(ats_panel_poll_is_following(&p));

    /* Stop with a request already in flight. By design this does NOT abort it
     * -- aborting would leave the shared queue claimed -- so that one reply is
     * still expected; what must not happen is a reschedule after it. */
    t = run_until_send(&p, &log, t, 10, 5000);
    ats_panel_poll_follow_stop(&p);
    feed_area_status(&p, 1, 0x88, t);        /* still unsettled, deliberately */

    unsigned after_stop = log.count;
    for (int i = 0; i < 50; i++) {
        ats_panel_poll_tick(&p, t + i * 1000);
    }
    EXPECT(!ats_panel_poll_is_following(&p));
    EXPECT_EQ_U(log.count, after_stop);
}

static void test_follow_stop_before_it_starts_also_latches(void)
{
    /* The same latch from the other side: a quiet window that arrives before
     * the first tick must not be undone by tick()'s state-driven re-arm. */
    ats_panel_poll_t p; ats_panel_cmd_t cmd; ats_panel_model_t m; send_log_t log;
    setup(&p, &cmd, &m, &log, 0, 0);
    populate_example_zones(&m);
    populate_example_areas(&m);
    int64_t t = settle_startup(&p, &log, &m, 0, 0x00);

    ats_model_set_area_armed(&m, 1, true, t);
    ats_panel_poll_follow_stop(&p);
    unsigned before = log.count;
    for (int i = 0; i < 50; i++) {
        ats_panel_poll_tick(&p, t + i * 1000);
    }
    EXPECT(!ats_panel_poll_is_following(&p));
    EXPECT_EQ_U(log.count, before);
}

static void test_follow_picks_up_an_exit_delay_it_never_saw_begin(void)
{
    /* The whole reason this is state-driven rather than event-triggered: a
     * bridge that connects mid-exit-delay never receives the 0x0B. Its seed
     * sweep is the only thing that can notice, and it must be enough. */
    ats_panel_poll_t p; ats_panel_cmd_t cmd; ats_panel_model_t m; send_log_t log;
    setup(&p, &cmd, &m, &log, 0, 0);
    populate_example_zones(&m);
    populate_example_areas(&m);

    const uint8_t normal[] = { 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63 };
    int64_t t = run_until_send(&p, &log, 0, 10, 5000);
    feed_zone_status(&p, 1, normal, sizeof(normal), t);
    t = run_until_send(&p, &log, t, 10, 5000);
    feed_area_status(&p, 1, 0x88, t);        /* seed sweep lands mid-exit-delay */
    t = run_until_send(&p, &log, t, 10, 5000);
    feed_area_status(&p, 2, 0x00, t);

    EXPECT(ats_panel_poll_is_following(&p));
    EXPECT(ats_model_find_area(&m, 1)->exit_time);
}

int main(void)
{
    test_zone_seed_single_chunk_then_areas();
    test_zone_multi_chunk_paging();
    test_periodic_reschedule();
    test_area_timeout_skips_and_continues();
    test_no_zones_or_areas_completes_instantly();
    test_on_result_callback_fires_for_known_entries_only();
    test_output_seed_poll_walks_configured_list();
    test_output_poll_reschedules_on_interval();
    test_output_status_classifies_inverted_pair_too();
    test_follow_starts_when_an_area_is_unsettled();
    test_follow_polls_only_the_unsettled_area();
    test_follow_stops_when_the_exit_delay_ends();
    test_follow_gives_up_and_does_not_restart();
    test_follow_stop_is_honoured_and_does_not_resume();
    test_follow_stop_before_it_starts_also_latches();
    test_follow_picks_up_an_exit_delay_it_never_saw_begin();
    return test_summary("test_panel_poll");
}
