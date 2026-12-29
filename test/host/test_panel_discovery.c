/* panel_discovery.c's own protocol logic, driven with
 * synthetic ats_frame_t responses rather than through mock_panel.c/the
 * byte-stream framer -- framing itself is already covered by
 * test_frame.c/test_framer.c, so these tests go straight at discovery's
 * state machine: phase sequencing, the two CMD 0x25 response shapes,
 * the empty-table retry rule, the
 * TABLE=0x17 NAK -> 0x1D fallback, and multi-page paging.
 *
 * Fixture records for zones/areas/words are real captured bytes
 *  -- the same ones test/host/mock_panel.c
 * serves, so a full end-to-end run through panel_session (test_panel_session.c)
 * and this focused test agree on what "correct" looks like.
 */

#include <string.h>

#include "ats_frame.h"
#include "panel_discovery.h"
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

/* Ticks forward in `step` increments until a new request goes out (send_log
 * count increases) or `max_ms` of virtual time passes. Returns the new
 * clock value. Use for "the very next thing is a send" (e.g. right after
 * start() or right after feeding a page's response, before its own tail
 * has had a chance to time out) -- NOT for "wait for this phase to
 * finish", which can involve several more sends (the tail's own retries)
 * before the phase actually changes; use run_until_phase_change for that. */
static int64_t run_until_send(ats_panel_discovery_t *d, send_log_t *log, int64_t t,
                               int64_t step, int64_t max_ms)
{
    unsigned start_count = log->count;
    int64_t elapsed = 0;
    while (log->count == start_count && !ats_panel_discovery_is_done(d) && elapsed < max_ms) {
        t += step;
        elapsed += step;
        ats_panel_discovery_tick(d, t);
    }
    return t;
}

/* Ticks forward until `d->phase` changes AND the new phase's first request
 * has actually gone out (or discovery finishes, or `max_ms` passes) --
 * spans a phase's whole tail (however many empty-page retries it takes to
 * time out and move on) plus the new phase's own settle delay, so the
 * caller can feed a response for the new phase immediately afterward
 * without racing the still-pending send. */
static int64_t run_until_phase_change(ats_panel_discovery_t *d, send_log_t *log, int64_t t,
                                       int64_t step, int64_t max_ms)
{
    ats_discovery_phase_t start_phase = d->phase;
    int64_t elapsed = 0;

    /* Stage 1: wait for the phase to actually change -- the tail's own
     * empty-page retries send several times first (log.count moves) while
     * still in `start_phase`, so counting sends alone can't tell "still
     * retrying this phase" apart from "moved on"; the phase field can. */
    while (d->phase == start_phase && !ats_panel_discovery_is_done(d) && elapsed < max_ms) {
        t += step;
        elapsed += step;
        ats_panel_discovery_tick(d, t);
    }

    /* Stage 2: the new phase's first request is armed via a deferred
     * settle delay (ATS_DISC_SETTLE_MS), not sent immediately on entry --
     * tick past that too so the caller can feed a response right away. */
    unsigned after_count = log->count;
    while (log->count == after_count && !ats_panel_discovery_is_done(d) && elapsed < max_ms) {
        t += step;
        elapsed += step;
        ats_panel_discovery_tick(d, t);
    }
    return t;
}

static void feed_multi(ats_panel_discovery_t *d, uint8_t table, uint8_t reclen,
                        const uint8_t *records, unsigned count, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = true;
    f.seq = 0;
    f.cmd = 0x7D;
    f.payload[0] = table;
    f.payload[1] = reclen;
    memcpy(&f.payload[2], records, (size_t)reclen * count);
    f.len = (uint8_t)(2 + (unsigned)reclen * count);
    ats_panel_discovery_on_frame(d, &f, now_ms);
}

static void feed_single(ats_panel_discovery_t *d, uint8_t table, const uint8_t *record,
                         uint8_t reclen, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = true;
    f.seq = 0;
    f.cmd = table;
    memcpy(f.payload, record, reclen);
    f.len = reclen;
    ats_panel_discovery_on_frame(d, &f, now_ms);
}

static void feed_nak(ats_panel_discovery_t *d, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = false;
    f.seq = 0;
    f.type = ATS_TYPE_TABLE_NOT_FOUND;
    ats_panel_discovery_on_frame(d, &f, now_ms);
}

static void feed_ack(ats_panel_discovery_t *d, int64_t now_ms)
{
    ats_frame_t f;
    memset(&f, 0, sizeof(f));
    f.is_long = false;
    f.seq = 0;
    f.type = ATS_TYPE_ACK;
    ats_panel_discovery_on_frame(d, &f, now_ms);
}

/* Real records from a real panel. */
static const uint8_t kZone1[24] = {
    0x01, 0x00, 0x0D, 0x01, 0x00, 0x00, 0xE1, 0x00,
    0x87, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x02,
    0xD0, 0x00, 0x10, 0x0F, 0x00, 0x01, 0x00, 0x00,
};
static const uint8_t kArea1[30] = {
    0x01, 0x86, 0x03, 0x1E, 0x1E, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x01, 0x00, 0x8F, 0x4A, 0x4A, 0x0D,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t kArea2[30] = {
    0x02, 0x8C, 0x03, 0x1E, 0x1E, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0x0D,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t kWordSlot3[17] = { 0x03, 'G', 'r', 'o', 'u', 'n', 'd', ' ',
                                         'F', 'l', 'o', 'o', 'r', 0, 0, 0, 0 };
static const uint8_t kWordSlot4[17] = { 0x04, 'C', 'l', 'o', 's', 'e', 't', 0,
                                         0, 0, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t kUser1[28] = {
    0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 'T', 'e',
    's',  't',  ' ',  'U',  's',  'e',  'r', 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t kIumUser1[35] = {
    0x01, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    'J', 'a', 'n', 'e', ' ', 'v', 'a', 'n', ' ', 'E', 'x', 'a', 'm', 'p', 'l', 'e',
};

/* The two reporting-gate records. Contents are arbitrary here on purpose:
 * nothing in the firmware decodes a single field of either one yet (see
 * panel_discovery.h), so what these tests pin down is the request shape,
 * the "one record is the whole table" flow, and that the bytes survive
 * verbatim into comp_opts/print_opts for a human to read. Lengths are the
 * real ones from the vendor driver: 75 and 3. */
static const uint8_t kCompOpts[75] = { 0x01, 0x02, 0x03, [74] = 0xAA };
static const uint8_t kPrintOpts[3] = { 0x11, 0x22, 0x33 };

static void setup(ats_panel_discovery_t *d, ats_panel_cmd_t *cmd, ats_panel_model_t *model,
                   send_log_t *log)
{
    ats_panel_cmd_init(cmd);
    ats_model_init(model);
    memset(log, 0, sizeof(*log));
    ats_panel_transport_t transport = { .ctx = log, .write = stub_write };
    ats_panel_discovery_init(d, 0x60, &transport, cmd, model);
}

static void test_full_discovery_from_real_bytes(void)
{
    ats_panel_discovery_t d;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&d, &cmd, &model, &log);

    int64_t t = 0;
    ats_panel_discovery_start(&d, t);

    /* WORDS phase first (see panel_discovery.h's ordering rationale).
     * Mode C request: [TABLE][START][END]. */
    t = run_until_send(&d, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[3], 0x25); /* CMD */
    EXPECT_EQ_U(log.last[4], 3);    /* LEN: mode C */
    EXPECT_EQ_U(log.last[5], 0x38); /* TABLE */
    EXPECT_EQ_U(log.last[6], 1);    /* START */
    EXPECT_EQ_U(log.last[7], 0xFF); /* END */

    uint8_t words[34];
    memcpy(words, kWordSlot3, 17);
    memcpy(words + 17, kWordSlot4, 17);
    feed_multi(&d, 0x38, 17, words, 2, t);
    EXPECT_EQ_U(d.custom_word_count, 2);

    /* Tail: nothing past the fixture data -- silence, resolved by timeout,
     * moves on to ZONES. */
    t = run_until_phase_change(&d, &log, t, 100, 20000);
    EXPECT_EQ_U(d.phase, ATS_DISC_ZONES);

    /* ZONES: single-record response shape (CMD == TABLE). */
    feed_single(&d, 0x30, kZone1, sizeof(kZone1), t);
    ats_model_zone_t *z = ats_model_find_zone(&model, 1);
    EXPECT(z != NULL);
    if (z) {
        EXPECT(strcmp(z->name, "Hall Closet") == 0);
        EXPECT_EQ_U(z->type, 0x0D);
        EXPECT_EQ_U(z->area_mask, 0x0001);
    }

    t = run_until_phase_change(&d, &log, t, 100, 20000);
    EXPECT_EQ_U(d.phase, ATS_DISC_AREAS);

    /* AREAS: multi-record response shape (CMD 0x7D) with one record. */
    feed_multi(&d, 0x31, 30, kArea1, 1, t);
    ats_model_area_t *a = ats_model_find_area(&model, 1);
    EXPECT(a != NULL);
    if (a) {
        EXPECT(strcmp(a->name, "Ground Floor") == 0);
    }

    t = run_until_phase_change(&d, &log, t, 100, 20000);
    EXPECT_EQ_U(d.phase, ATS_DISC_USERS);

    /* USERS: single-record response shape again. */
    feed_single(&d, 0x17, kUser1, sizeof(kUser1), t);
    ats_model_user_t *u = ats_model_find_user(&model, 1);
    EXPECT(u != NULL);
    if (u) {
        EXPECT(strcmp(u->name, "Test User") == 0);
    }

    /* Tail: the panel never answers past this one user (same "nothing past
     * the last record" behaviour every phase's tail exercises) -- still
     * costs the usual 3 timeout retries before USERS is accepted as
     * complete, then the two mode-A option reads follow. */
    t = run_until_phase_change(&d, &log, t, 100, 30000);
    EXPECT_EQ_U(d.phase, ATS_DISC_COMP_OPTS);

    /* Mode A request shape: `25 01 1e`, one payload byte, no range --
     * unlike every phase above it. */
    EXPECT_EQ_U(log.last[3], 0x25); /* CMD */
    EXPECT_EQ_U(log.last[4], 0x01); /* LEN */
    EXPECT_EQ_U(log.last[5], 0x1E); /* TABLE */

    feed_single(&d, 0x1E, kCompOpts, sizeof(kCompOpts), t);
    EXPECT_EQ_U(d.comp_opts_len, sizeof(kCompOpts));
    EXPECT_EQ_U(d.comp_opts[0], kCompOpts[0]);
    EXPECT_EQ_U(d.comp_opts[sizeof(kCompOpts) - 1], kCompOpts[sizeof(kCompOpts) - 1]);

    /* One record is the whole table: no paging, no waiting for an
     * end-of-table ACK, straight on to the printer read. */
    t = run_until_send(&d, &log, t, 50, 2000);
    EXPECT_EQ_U(d.phase, ATS_DISC_PRINT_OPTS);
    EXPECT_EQ_U(log.last[5], 0x40);

    feed_single(&d, 0x40, kPrintOpts, sizeof(kPrintOpts), t);
    EXPECT_EQ_U(d.print_opts_len, sizeof(kPrintOpts));
    EXPECT(ats_panel_discovery_is_done(&d));
}

/* A panel that refuses both option tables must not delay discovery: the
 * mode-A phases are exempt from the 3x20s empty-retry ladder, so a NAK
 * ends each of them immediately and *_len stays 0 ("we don't know"),
 * rather than asserting anything about the panel's reporting gates. */
static void test_option_reads_absent_do_not_stall(void)
{
    ats_panel_discovery_t d;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&d, &cmd, &model, &log);

    int64_t t = 0;
    d.phase = ATS_DISC_COMP_OPTS;
    d.start = 1;
    d.phase_records = 0;
    d.phase_attempt = 0;
    d.req_attempt = 0;
    d.pending_send = true;
    d.pending_until_ms = t;
    ats_panel_discovery_tick(&d, t);
    EXPECT_EQ_U(log.count, 1);

    feed_nak(&d, t);
    EXPECT_EQ_U(d.phase, ATS_DISC_PRINT_OPTS);
    EXPECT_EQ_U(d.comp_opts_len, 0);

    t = run_until_send(&d, &log, t, 50, 2000);
    feed_nak(&d, t);
    EXPECT(ats_panel_discovery_is_done(&d));
    EXPECT_EQ_U(d.print_opts_len, 0);
}

static void test_empty_table_retries_then_accepts(void)
{
    ats_panel_discovery_t d;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&d, &cmd, &model, &log);

    int64_t t = 0;
    ats_panel_discovery_start(&d, t);

    /* The panel never answers a single WORDS request:
 * 3 phase attempts, 20s gap between them, before accepting the
     * table as genuinely empty. */
    int64_t elapsed = 0;
    while (d.phase == ATS_DISC_WORDS && elapsed < 200000) {
        t += 200;
        elapsed += 200;
        ats_panel_discovery_tick(&d, t);
    }

    EXPECT_EQ_U(d.phase, ATS_DISC_ZONES);
    EXPECT_EQ_U(d.custom_word_count, 0);
    /* Lower bound proves the 3x(request retries) + 2x20s gaps actually
     * ran, rather than the phase being skipped or mis-accepted early:
     * 3 attempts x 3 request timeouts x 5s, plus 2 x 20s gaps. */
    EXPECT(elapsed >= 3 * 3 * 5000 + 2 * 20000);
}

/* The word list is empty in a default build, so a name using an unknown
 * built-in word must become a usable number, and the word numbers must be
 * kept for the log. */
static void test_unknown_words_fall_back_to_number(void)
{
    ats_panel_discovery_t d;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&d, &cmd, &model, &log);

    uint8_t zone[24];
    memcpy(zone, kZone1, sizeof(zone));
    zone[0] = 3;
    zone[8] = 0x88; /* word 904: not in this panel's own words */
    d.phase = ATS_DISC_ZONES;
    d.start = 1;
    d.pending_send = true;
    ats_panel_discovery_tick(&d, 0);
    feed_single(&d, 0x30, zone, sizeof(zone), 0);

    ats_model_zone_t *z = ats_model_find_zone(&model, 3);
    EXPECT(z != NULL && strcmp(z->name, "Zone 3") == 0);
    EXPECT_EQ_U(d.missing_count, 1);
    EXPECT(!d.missing[0].is_area);
    EXPECT_EQ_U(d.missing[0].number, 3);
    EXPECT_EQ_U(d.missing[0].word_count, 2);
    EXPECT_EQ_U(d.missing[0].words[0], 225);
    EXPECT_EQ_U(d.missing[0].words[1], 904);
}

static void test_bare_ack_ends_page_immediately(void)
{
    /* Confirmed live 2026-08-13: a real panel signals "no more data" with a
     * bare ACK, not silence -- for every table, not
     * just ranged (Mode C) reads as the spec text was written about. Before
     * this was handled, every phase's tail burned 3x5s of real timeouts
     * before the retry logic gave up on its own; this test pins the fast
     * path so that regression can't come back unnoticed. */
    ats_panel_discovery_t d;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&d, &cmd, &model, &log);

    /* Jump straight to a fresh AREAS phase (white-box, see other tests in
     * this file). */
    int64_t t = 0;
    d.phase = ATS_DISC_AREAS;
    d.start = 1;
    d.phase_records = 0;
    d.phase_attempt = 0;
    d.req_attempt = 0;
    d.pending_send = true;
    d.pending_until_ms = t;
    ats_panel_discovery_tick(&d, t);
    EXPECT_EQ_U(log.count, 1);

    feed_multi(&d, 0x31, 30, kArea1, 1, t);
    EXPECT_EQ_U(d.phase_records, 1);

    t = run_until_send(&d, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 2); /* the page-2 request */

    unsigned req_attempt_before = d.req_attempt;
    feed_ack(&d, t); /* "no more area records" -- no wait needed */
    EXPECT_EQ_U(d.req_attempt, req_attempt_before); /* untouched: not the timeout path */
    EXPECT_EQ_U(d.phase, ATS_DISC_USERS); /* advanced past AREAS immediately, same `t` */
}

static void test_users_nak_falls_back_to_ium(void)
{
    ats_panel_discovery_t d;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&d, &cmd, &model, &log);

    /* Jump straight to a fresh USERS phase (white-box: the struct isn't
     * opaque) -- this test is about the 0x17->0x1D fallback specifically,
     * not the WORDS/ZONES/AREAS phases already covered above. */
    int64_t t = 0;
    d.phase = ATS_DISC_USERS;
    d.start = 1;
    d.phase_records = 0;
    d.phase_attempt = 0;
    d.req_attempt = 0;
    d.pending_send = true;
    d.pending_until_ms = t;
    ats_panel_discovery_tick(&d, t);
    EXPECT_EQ_U(log.count, 1);

    /* Definitive "no such table" on the very first request -- must switch
     * immediately, not burn the 20s empty-retry budget. */
    feed_nak(&d, t);
    EXPECT_EQ_U(d.phase, ATS_DISC_USERS_IUM);
    EXPECT_EQ_U(d.phase_attempt, 0);
    EXPECT_EQ_U(d.phase_records, 0);

    t = run_until_send(&d, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 2);
    EXPECT_EQ_U(log.last[5], 0x1D); /* now requesting the fallback table */

    feed_single(&d, 0x1D, kIumUser1, sizeof(kIumUser1), t);
    ats_model_user_t *u = ats_model_find_user(&model, 1);
    EXPECT(u != NULL);
    if (u) {
        EXPECT(strcmp(u->name, "Jane van Example") == 0);
    }

    /* Budget covers the IUM tail's 3x5s of timeout retries plus one 5s
     * timeout for each of the two mode-A option reads this panel never
     * answers -- they hold discovery up for one attempt each and no more,
     * which is the whole point of their retry exemption. */
    int64_t elapsed = 0;
    while (!ats_panel_discovery_is_done(&d) && elapsed < 40000) {
        t += 100;
        elapsed += 100;
        ats_panel_discovery_tick(&d, t);
    }
    EXPECT(ats_panel_discovery_is_done(&d));
    EXPECT_EQ_U(d.comp_opts_len, 0);
    EXPECT_EQ_U(d.print_opts_len, 0);
}

static void test_multi_page_paging(void)
{
    ats_panel_discovery_t d;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&d, &cmd, &model, &log);

    /* Jump straight to a fresh AREAS phase (white-box, see above) --
     * paging correctness is independent of which table it's exercised on. */
    int64_t t = 0;
    d.phase = ATS_DISC_AREAS;
    d.start = 1;
    d.phase_records = 0;
    d.phase_attempt = 0;
    d.req_attempt = 0;
    d.pending_send = true;
    d.pending_until_ms = t;
    ats_panel_discovery_tick(&d, t);
    EXPECT_EQ_U(log.count, 1);
    EXPECT_EQ_U(log.last[6], 1); /* mode C payload: [TABLE][START][END] */

    feed_multi(&d, 0x31, 30, kArea1, 1, t);

    /* Paging must advance START past the record just received (area 1),
     * not restart from 1 -- this is the off-by-one the reference
     * implementation's read_area_names/read_users guard against too. */
    t = run_until_send(&d, &log, t, 50, 2000);
    EXPECT_EQ_U(log.count, 2);
    EXPECT_EQ_U(log.last[6], 2);

    feed_multi(&d, 0x31, 30, kArea2, 1, t);

    EXPECT_EQ_U(model.area_count, 2);
    EXPECT(ats_model_find_area(&model, 1) != NULL);
    EXPECT(ats_model_find_area(&model, 2) != NULL);
}

/* piece 1: offset 5 bit 7 (`print-unseals`) decodes into
 * a new `reports_changes` config field, exactly like type/area_mask.
 * the design's confirmed table, real captured bytes: on the
 * panel, exactly zones 3 and 17 have the bit set (the "after" record, both
 * with offset 5 = 0x80) and the other five programmed zones don't (the
 * "before" record, offset 5 = 0x00) -- checked in both directions, per
 * the project's "validate against full ground truth" rule, not just the two
 * that changed. */
static void test_print_unseals_flag_decoded(void)
{
    ats_panel_discovery_t d;
    ats_panel_cmd_t cmd;
    ats_panel_model_t model;
    send_log_t log;
    setup(&d, &cmd, &model, &log);

    static const uint8_t records[7][24] = {
        { 0x01, 0x00, 0x0D, 0x01, 0x00, 0x00, 0xE1, 0x00, 0x87, 0x00, 0x00, 0x00,
          0x00, 0x00, 0x0C, 0x02, 0xD0, 0x00, 0x10, 0x0F, 0x00, 0x01, 0x00, 0x00 }, /* zone  1, Hall Closet, unflagged */
        { 0x02, 0x00, 0x02, 0x01, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00,
          0x00, 0x00, 0x02, 0x02, 0xD0, 0x00, 0x10, 0x0F, 0x00, 0x02, 0x00, 0x00 }, /* zone  2, Living Room, unflagged */
        { 0x03, 0x00, 0x02, 0x04, 0x00, 0x80, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00,
          0x00, 0x00, 0x00, 0x02, 0xD0, 0x00, 0x10, 0x0F, 0x00, 0x03, 0x00, 0x00 }, /* zone  3, Kitchen, FLAGGED */
        { 0x11, 0x00, 0x0D, 0x01, 0x00, 0x80, 0xE1, 0x00, 0x96, 0x00, 0x08, 0x00,
          0x00, 0x00, 0x20, 0x02, 0xD0, 0x00, 0x10, 0x0F, 0x00, 0x04, 0x00, 0x00 }, /* zone 17, Front Door, FLAGGED */
        { 0x12, 0x00, 0x02, 0x01, 0x00, 0x00, 0xA9, 0x00, 0x00, 0x00, 0x00, 0x00,
          0x00, 0x00, 0x00, 0x02, 0xD0, 0x00, 0x10, 0x0F, 0x00, 0x04, 0x00, 0x00 }, /* zone 18, Garage, unflagged */
        { 0x21, 0x00, 0x0D, 0x02, 0x00, 0x00, 0x69, 0x00, 0x00, 0x00, 0x00, 0x00,
          0x00, 0x00, 0x01, 0x02, 0xD0, 0x00, 0x10, 0x0F, 0x00, 0x04, 0x00, 0x00 }, /* zone 33, Overloop, unflagged */
        { 0x22, 0x00, 0x43, 0x00, 0x00, 0x00, 0x52, 0x00, 0x1B, 0x00, 0x00, 0x00,
          0x00, 0x00, 0x08, 0x02, 0xD0, 0x00, 0x10, 0x0F, 0x00, 0x04, 0x00, 0x00 }, /* zone 34, Fire Attic, unflagged */
    };

    /* Jump straight to a fresh ZONES phase (white-box, same pattern as
     * test_bare_ack_ends_page_immediately/test_multi_page_paging above). */
    int64_t t = 0;
    d.phase = ATS_DISC_ZONES;
    d.start = 1;
    d.phase_records = 0;
    d.phase_attempt = 0;
    d.req_attempt = 0;
    d.pending_send = true;
    d.pending_until_ms = t;
    ats_panel_discovery_tick(&d, t);
    EXPECT_EQ_U(log.count, 1);

    feed_multi(&d, 0x30, 24, &records[0][0], 7, t);
    EXPECT_EQ_U(model.zone_count, 7);

    const ats_model_zone_t *z1 = ats_model_find_zone(&model, 1);
    const ats_model_zone_t *z2 = ats_model_find_zone(&model, 2);
    const ats_model_zone_t *z3 = ats_model_find_zone(&model, 3);
    const ats_model_zone_t *z17 = ats_model_find_zone(&model, 17);
    const ats_model_zone_t *z18 = ats_model_find_zone(&model, 18);
    const ats_model_zone_t *z33 = ats_model_find_zone(&model, 33);
    const ats_model_zone_t *z34 = ats_model_find_zone(&model, 34);
    EXPECT(z1 && z2 && z3 && z17 && z18 && z33 && z34);

    EXPECT(!z1->reports_changes);
    EXPECT(!z2->reports_changes);
    EXPECT(z3->reports_changes);  /* Kitchen -- flagged */
    EXPECT(z17->reports_changes); /* Front Door -- flagged */
    EXPECT(!z18->reports_changes);
    EXPECT(!z33->reports_changes);
    EXPECT(!z34->reports_changes);
}

int main(void)
{
    test_full_discovery_from_real_bytes();
    test_empty_table_retries_then_accepts();
    test_unknown_words_fall_back_to_number();
    test_bare_ack_ends_page_immediately();
    test_users_nak_falls_back_to_ium();
    test_multi_page_paging();
    test_print_unseals_flag_decoded();
    test_option_reads_absent_do_not_stall();
    return test_summary("test_panel_discovery");
}
