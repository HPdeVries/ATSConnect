/* "panel/ session + keepalive + liveness | Connects to
 * mock, survives injected silence".
 *
 * The session and the mock panel are wired through an explicit "wire"
 * buffer pumped by the test loop BETWEEN calls into the session, never
 * synchronously inside transport.write(). That matters: a real UART write
 * just queues bytes for the hardware and returns immediately, with the
 * panel's reply arriving later on a separate task. Feeding the mock's
 * reply straight back into the session from inside transport.write() would
 * make it reentrant in a way the real firmware never is (a frame could
 * arrive before the send that provoked it has finished updating session
 * state) -- purely a test-harness hazard, not a real one, but avoided here
 * by construction rather than relied upon.
 */

#include <string.h>

#include "ats_datetime.h"
#include "ats_frame.h"
#include "ats_framer.h"
#include "mock_panel.h"
#include "panel_session.h"
#include "test_util.h"

#define ADDR 1
#define PASSWORD "0123456789"

typedef struct {
    uint8_t buf[4096];
    size_t  len;
} wire_buf_t;

static void wire_append(wire_buf_t *w, const uint8_t *data, size_t len)
{
    size_t space = sizeof(w->buf) - w->len;
    size_t take = (len < space) ? len : space;
    memcpy(w->buf + w->len, data, take);
    w->len += take;
}

static void transport_write(void *ctx, const uint8_t *buf, size_t len)
{
    wire_append((wire_buf_t *)ctx, buf, len);
}

typedef struct {
    ats_panel_state_t last_old;
    ats_panel_state_t last_new;
    unsigned          change_count;
} state_log_t;

static void on_state_change(void *ctx, ats_panel_state_t old_state, ats_panel_state_t new_state)
{
    state_log_t *log = (state_log_t *)ctx;
    log->last_old = old_state;
    log->last_new = new_state;
    log->change_count++;
}

typedef struct {
    ats_panel_session_t *session;
    int64_t               now_ms;
} frame_ctx_t;

static void on_client_frame(void *ctx, const ats_frame_t *frame, const uint8_t *raw, size_t raw_len)
{
    (void)raw;
    (void)raw_len;
    frame_ctx_t *fc = (frame_ctx_t *)ctx;
    ats_panel_session_on_frame(fc->session, frame, fc->now_ms);
}

/* Delivers whatever the session queued to the mock, then delivers whatever
 * the mock replied with back to the session -- one full round trip. */
static void pump(mock_panel_t *mock, wire_buf_t *to_panel, ats_framer_t *client_rx)
{
    if (to_panel->len > 0) {
        mock_panel_feed(mock, to_panel->buf, to_panel->len);
        to_panel->len = 0;
    }
    uint8_t out[1024];
    size_t n = mock_panel_take_output(mock, out, sizeof(out));
    if (n > 0) {
        ats_framer_feed(client_rx, out, n);
    }
}

/* Advances virtual time in `step_ms` increments, ticking and pumping each
 * step, until `state` is reached or `max_ms` of virtual time has elapsed.
 * Returns the final now_ms. */
static int64_t run_until(ats_panel_session_t *s, frame_ctx_t *fc, mock_panel_t *mock,
                          wire_buf_t *to_panel, ats_framer_t *client_rx,
                          ats_panel_state_t target, int64_t step_ms, int64_t max_ms)
{
    int64_t elapsed = 0;
    while (ats_panel_session_get_state(s) != target && elapsed < max_ms) {
        fc->now_ms += step_ms;
        elapsed += step_ms;
        ats_panel_session_tick(s, fc->now_ms);
        pump(mock, to_panel, client_rx);
    }
    return fc->now_ms;
}

static void setup_addr(ats_panel_session_t *s, mock_panel_t *mock, wire_buf_t *to_panel,
                       ats_framer_t *client_rx, frame_ctx_t *fc, state_log_t *log, uint8_t addr)
{
    memset(to_panel, 0, sizeof(*to_panel));
    mock_panel_init(mock, addr, PASSWORD);

    ats_panel_config_t cfg = { .addr = addr };
    strcpy(cfg.password, PASSWORD);
    ats_panel_transport_t transport = { .ctx = to_panel, .write = transport_write };

    memset(log, 0, sizeof(*log));
    bool ok = ats_panel_session_init(s, &cfg, &transport, on_state_change, log);
    EXPECT(ok);

    fc->session = s;
    fc->now_ms = 0;
    ats_framer_init(client_rx, ats_frame_type_resp(addr), fc, on_client_frame, NULL);
}

static void setup(ats_panel_session_t *s, mock_panel_t *mock, wire_buf_t *to_panel,
                  ats_framer_t *client_rx, frame_ctx_t *fc, state_log_t *log)
{
    setup_addr(s, mock, to_panel, client_rx, fc, log, ADDR);
}

static void test_reaches_ready(void)
{
    ats_panel_session_t s;
    mock_panel_t mock;
    wire_buf_t to_panel;
    ats_framer_t client_rx;
    frame_ctx_t fc;
    state_log_t log;
    setup(&s, &mock, &to_panel, &client_rx, &fc, &log);

    ats_panel_session_start(&s, fc.now_ms);
    pump(&mock, &to_panel, &client_rx);

    /* Bound generous enough for discovery:
     * the mock only ever serves one page per table, so every phase's tail
     * resolves via 3x5s request timeouts before moving on -- ~15-16s per
     * table x 4 tables (words/zones/areas/users) is the expected shape,
     * not a sign anything is stuck. */
    run_until(&s, &fc, &mock, &to_panel, &client_rx, ATS_PANEL_READY, 50, 90000);

    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_READY);
    EXPECT_EQ_U(mock.login_ok_count, 1);
    EXPECT_EQ_U(mock.ui_control_count, 1);
    EXPECT_EQ_U(mock.node_type_count, 1);
    EXPECT_EQ_U(mock.version_count, 1);
    EXPECT(mock.command_log_count >= 5);
    if (mock.command_log_count >= 5) {
        EXPECT_EQ_U(mock.command_log[0], 0x01); /* login */
        EXPECT_EQ_U(mock.command_log[1], 0x91); /* UI-control, exactly once and before all reads */
        EXPECT_EQ_U(mock.command_log[2], 0x25); /* early panel-clock t0 read */
        EXPECT_EQ_U(mock.command_log[3], 0x7A); /* node type */
        EXPECT_EQ_U(mock.command_log[4], 0x23); /* long CMD 0x23: firmware version, not event poll */
    }
    EXPECT_EQ_U(mock.short_event_poll_count, 0);
    EXPECT_EQ_U(mock.titan_event_ack_count, 0);
    EXPECT(strcmp(s.version_str, "3001.0407.10") == 0);
}

/* pin the exact address-1 fixture and prove a non-default address
 * is built through ats_frame_type_cmd(), not hidden in a hard-coded byte
 * string. Stop before feeding the UI write into the mock so the wire buffer
 * contains exactly that one frame. */
static void test_ui_control_exact_frame_and_address(void)
{
    for (uint8_t addr = 1; addr <= 2; addr++) {
        ats_panel_session_t s;
        mock_panel_t mock;
        wire_buf_t to_panel;
        ats_framer_t client_rx;
        frame_ctx_t fc;
        state_log_t log;
        setup_addr(&s, &mock, &to_panel, &client_rx, &fc, &log, addr);

        ats_panel_session_start(&s, fc.now_ms);
        pump(&mock, &to_panel, &client_rx); /* wake-up */
        fc.now_ms += 200;
        ats_panel_session_tick(&s, fc.now_ms);
        pump(&mock, &to_panel, &client_rx); /* login + ACK */
        fc.now_ms += 200;
        ats_panel_session_tick(&s, fc.now_ms); /* UI-control, deliberately not pumped */

        uint8_t expected[ATS_MAX_FRAME_LEN];
        static const uint8_t payload[3] = { 0x81, 0x00, 0xFE };
        size_t expected_len = ats_frame_build_long(ats_frame_type_cmd(addr), 0, 0x91,
                                                   payload, sizeof(payload), expected, sizeof(expected));
        EXPECT_EQ_U(to_panel.len, expected_len);
        EXPECT(memcmp(to_panel.buf, expected, expected_len) == 0);
        if (addr == 1) {
            static const uint8_t captured_fixture[] = {
                0x5E, 0x60, 0x00, 0x91, 0x03, 0x81, 0x00, 0xFE, 0x57, 0x37,
            };
            EXPECT_EQ_U(to_panel.len, sizeof(captured_fixture));
            EXPECT(memcmp(to_panel.buf, captured_fixture, sizeof(captured_fixture)) == 0);
        }
    }
}

static void test_ui_control_retries_then_continues(void)
{
    ats_panel_session_t s;
    mock_panel_t mock;
    wire_buf_t to_panel;
    ats_framer_t client_rx;
    frame_ctx_t fc;
    state_log_t log;
    setup(&s, &mock, &to_panel, &client_rx, &fc, &log);
    mock_panel_set_ui_control_silent_attempts(&mock, 2);

    ats_panel_session_start(&s, fc.now_ms);
    pump(&mock, &to_panel, &client_rx);
    run_until(&s, &fc, &mock, &to_panel, &client_rx, ATS_PANEL_READY, 100, 100000);

    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_READY);
    EXPECT_EQ_U(mock.login_ok_count, 1);
    EXPECT_EQ_U(mock.ui_control_count, 3);
    EXPECT_EQ_U(mock.node_type_count, 1);
}

static void test_ui_control_three_timeouts_enter_backoff(void)
{
    ats_panel_session_t s;
    mock_panel_t mock;
    wire_buf_t to_panel;
    ats_framer_t client_rx;
    frame_ctx_t fc;
    state_log_t log;
    setup(&s, &mock, &to_panel, &client_rx, &fc, &log);
    mock_panel_set_ui_control_silent_attempts(&mock, 3);

    ats_panel_session_start(&s, fc.now_ms);
    pump(&mock, &to_panel, &client_rx);
    run_until(&s, &fc, &mock, &to_panel, &client_rx, ATS_PANEL_BACKOFF, 100, 15000);

    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_BACKOFF);
    EXPECT_EQ_U(mock.login_ok_count, 1);
    EXPECT_EQ_U(mock.ui_control_count, 3);
    EXPECT_EQ_U(mock.node_type_count, 0);
    EXPECT(!s.events_active);
}

typedef struct {
    unsigned count;
    bool     last_live;
} early_event_log_t;

static void capture_early_event(void *ctx, const ats_decoded_event_t *ev)
{
    early_event_log_t *log = (early_event_log_t *)ctx;
    log->count++;
    log->last_live = ev->is_live;
}

/* UI-control can release history before node/version/discovery. This drives
 * an event into the real session dispatch in that exact gap and proves it is
 * decoded, ACKed with 0x73, and that its first 0x45 is not erased when READY
 * is reached later. */
static void test_event_between_ui_control_and_node_type_is_drained(void)
{
    ats_panel_session_t s;
    mock_panel_t mock;
    wire_buf_t to_panel;
    ats_framer_t client_rx;
    frame_ctx_t fc;
    state_log_t state_log;
    early_event_log_t event_log = { 0 };
    setup(&s, &mock, &to_panel, &client_rx, &fc, &state_log);
    ats_panel_session_set_event_cb(&s, capture_early_event, &event_log);

    ats_panel_session_start(&s, fc.now_ms);
    pump(&mock, &to_panel, &client_rx);
    fc.now_ms += 200;
    ats_panel_session_tick(&s, fc.now_ms);
    pump(&mock, &to_panel, &client_rx); /* login ACK */
    fc.now_ms += 200;
    ats_panel_session_tick(&s, fc.now_ms);
    pump(&mock, &to_panel, &client_rx); /* UI-control ACK initializes events */

    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_UI_CONTROL);
    EXPECT(s.events_active);
    mock_panel_push_event(&mock, 0);
    pump(&mock, &to_panel, &client_rx);
    EXPECT_EQ_U(event_log.count, 1);
    EXPECT(!event_log.last_live); /* no t0 yet: conservative startup backlog */

    fc.now_ms += 200;
    ats_panel_session_tick(&s, fc.now_ms); /* arm deferred event ACK */
    fc.now_ms += 200;
    ats_panel_session_tick(&s, fc.now_ms); /* send 0x73 */
    pump(&mock, &to_panel, &client_rx);
    EXPECT_EQ_U(mock.event_ack_count, 1);
    EXPECT_EQ_U(mock.node_type_count, 0); /* ACK really had priority */

    mock_panel_push_batch_complete(&mock, 0);
    pump(&mock, &to_panel, &client_rx);
    EXPECT(!s.events.backlog_active);

    run_until(&s, &fc, &mock, &to_panel, &client_rx, ATS_PANEL_READY, 50, 90000);
    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_READY);
    EXPECT(!s.events.backlog_active); /* enter_ready() must not reset the gate */
    EXPECT_EQ_U(mock.ui_control_count, 1);
    EXPECT_EQ_U(mock.short_event_poll_count, 0);
    EXPECT_EQ_U(mock.titan_event_ack_count, 0);
}

/* "ats_panel_session_poll_now() ... sets both due-times to
 * 0. Host-testable, and it is the whole of the design's panel-side work." No
 * need to reach READY for this -- it's a direct field zero, and this is
 * the whole of what the function does. */
static void test_poll_now_zeroes_due_times(void)
{
    ats_panel_session_t s;
    mock_panel_t mock;
    wire_buf_t to_panel;
    ats_framer_t client_rx;
    frame_ctx_t fc;
    state_log_t log;
    setup(&s, &mock, &to_panel, &client_rx, &fc, &log);

    s.poll.zone_due_ms = 999999;
    s.poll.area_due_ms = 888888;
    ats_panel_session_poll_now(&s);
    EXPECT_EQ_U(s.poll.zone_due_ms, 0);
    EXPECT_EQ_U(s.poll.area_due_ms, 0);
}

static void test_survives_silence_within_liveness_window(void)
{
    /* The mock keeps answering keepalives throughout -- 40s of virtual
     * time (well past what a truly silent panel would tolerate) must not
     * trip the liveness timeout as long as the panel is actually replying. */
    ats_panel_session_t s;
    mock_panel_t mock;
    wire_buf_t to_panel;
    ats_framer_t client_rx;
    frame_ctx_t fc;
    state_log_t log;
    setup(&s, &mock, &to_panel, &client_rx, &fc, &log);

    ats_panel_session_start(&s, fc.now_ms);
    pump(&mock, &to_panel, &client_rx);
    /* Bound generous enough for discovery:
     * the mock only ever serves one page per table, so every phase's tail
     * resolves via 3x5s request timeouts before moving on -- ~15-16s per
     * table x 4 tables (words/zones/areas/users) is the expected shape,
     * not a sign anything is stuck. */
    run_until(&s, &fc, &mock, &to_panel, &client_rx, ATS_PANEL_READY, 50, 90000);
    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_READY);

    for (int64_t i = 0; i < 40000; i += 200) {
        fc.now_ms += 200;
        ats_panel_session_tick(&s, fc.now_ms);
        pump(&mock, &to_panel, &client_rx);
        EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_READY);
    }
}

static void test_liveness_and_reconnect_after_real_silence(void)
{
    ats_panel_session_t s;
    mock_panel_t mock;
    wire_buf_t to_panel;
    ats_framer_t client_rx;
    frame_ctx_t fc;
    state_log_t log;
    setup(&s, &mock, &to_panel, &client_rx, &fc, &log);

    ats_panel_session_start(&s, fc.now_ms);
    pump(&mock, &to_panel, &client_rx);
    /* Bound generous enough for discovery:
     * the mock only ever serves one page per table, so every phase's tail
     * resolves via 3x5s request timeouts before moving on -- ~15-16s per
     * table x 4 tables (words/zones/areas/users) is the expected shape,
     * not a sign anything is stuck. */
    run_until(&s, &fc, &mock, &to_panel, &client_rx, ATS_PANEL_READY, 50, 90000);
    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_READY);
    EXPECT_EQ_U(mock.login_ok_count, 1);

    /* Now the panel goes silent -- unplugged, dead, whatever. */
    mock_panel_set_silent(&mock, true);

    /* Just under the 35s liveness threshold: must still read READY. */
    for (int64_t i = 0; i < 34000; i += 200) {
        fc.now_ms += 200;
        ats_panel_session_tick(&s, fc.now_ms);
        pump(&mock, &to_panel, &client_rx);
    }
    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_READY);

    /* Cross the threshold: BACKOFF must follow. */
    for (int64_t i = 0; i < 3000 && ats_panel_session_get_state(&s) == ATS_PANEL_READY; i += 200) {
        fc.now_ms += 200;
        ats_panel_session_tick(&s, fc.now_ms);
        pump(&mock, &to_panel, &client_rx);
    }
    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_BACKOFF);
    int64_t backoff_entered_ms = fc.now_ms;

    /* The panel needs >=20s between sessions (the project notes)
 * -- no reconnect attempt before then. The mock is still silent,
     * but even a login attempt (wake-up + login bytes) would show up as a
     * WAKEUP/LOGIN state; confirm it stays in BACKOFF for at least ~19s. */
    for (int64_t i = 0; i < 19000; i += 200) {
        fc.now_ms += 200;
        ats_panel_session_tick(&s, fc.now_ms);
        pump(&mock, &to_panel, &client_rx);
        EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_BACKOFF);
    }

    /* The panel comes back. Once the backoff delay elapses, the session
     * must reconnect on its own and reach READY again. */
    mock_panel_set_silent(&mock, false);
    /* Reconnect re-runs discovery too (full rediscovery after
     * every reconnect) -- same generous bound as the initial connect. */
    run_until(&s, &fc, &mock, &to_panel, &client_rx, ATS_PANEL_READY, 200, 90000);

    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_READY);
    EXPECT_EQ_U(mock.login_ok_count, 2); /* first session + the reconnect */
    EXPECT_EQ_U(mock.ui_control_count, 2); /* once per login, never once per device boot */
    EXPECT(fc.now_ms - backoff_entered_ms >= 20000); /* the >=20s floor was actually honoured */
}

typedef struct {
    bool     available;
    ats_datetime_t value;
} clock_now_stub_t;

static bool clock_now_stub(void *ctx, ats_datetime_t *out)
{
    clock_now_stub_t *n = (clock_now_stub_t *)ctx;
    if (!n->available) {
        return false;
    }
    *out = n->value;
    return true;
}

typedef struct {
    unsigned       count;
    bool           last_ok;
    bool           last_skew_known;
    int32_t        last_skew_seconds;
} clock_result_log_t;

static void capture_clock_result(void *ctx, bool ok, const ats_datetime_t *written, bool skew_known, int32_t skew_seconds)
{
    (void)written;
    clock_result_log_t *log = (clock_result_log_t *)ctx;
    log->count++;
    log->last_ok = ok;
    log->last_skew_known = skew_known;
    log->last_skew_seconds = skew_seconds;
}

/* Regression test for the 2026-08-14 bug: panel_session.c's READY on_frame
 * dispatch omitted ats_panel_clock_on_frame() from the long-frame branch,
 * so panel_clock's READ-phase reply (a long CMD 0x18 frame, the same shape
 * as panel_events' own t0 fetch) was silently dropped -- the read always
 * timed out and skew_known came back false on every real sync, even though
 * the write itself succeeded. This drives the clock module through the
 * REAL panel_session dispatch path (unlike test_panel_clock.c, which drives
 * ats_panel_clock_on_frame() directly and so never exercised the routing
 * bug at all) against the mock's fixed register-0x18 fixture
 * (2026-08-12 13:45:58, the same one test_ats_datetime.c's "event fixture"
 * pins) and a wall-clock value 30s later, and checks the measured skew
 * comes back known and exactly -30 (panel was running slow). */
static void test_clock_sync_measures_skew_through_real_dispatch(void)
{
    ats_panel_session_t s;
    mock_panel_t mock;
    wire_buf_t to_panel;
    ats_framer_t client_rx;
    frame_ctx_t fc;
    state_log_t log;
    setup(&s, &mock, &to_panel, &client_rx, &fc, &log);

    clock_now_stub_t now_stub = { .available = true,
                                   .value = { 2026, 8, 12, 13, 46, 28, false } }; /* 30s after the mock's fixture */
    clock_result_log_t result;
    memset(&result, 0, sizeof(result));
    ats_panel_session_set_clock_config(&s, true, clock_now_stub, &now_stub, capture_clock_result, &result);

    ats_panel_session_start(&s, fc.now_ms);
    pump(&mock, &to_panel, &client_rx);
    run_until(&s, &fc, &mock, &to_panel, &client_rx, ATS_PANEL_READY, 50, 90000);
    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_READY);

    /* Clock sync is due immediately on READY entry -- read (mock answers
     * instantly), 200ms settle, write (mock answers instantly), 200ms
     * settle. A few seconds of virtual time is generous. */
    int64_t elapsed = 0;
    while (result.count == 0 && elapsed < 10000) {
        fc.now_ms += 100;
        elapsed += 100;
        ats_panel_session_tick(&s, fc.now_ms);
        pump(&mock, &to_panel, &client_rx);
    }

    EXPECT_EQ_U(result.count, 1);
    EXPECT(result.last_ok);
    EXPECT(result.last_skew_known); /* the assertion the missing wiring would have failed */
    EXPECT_EQ_U(result.last_skew_seconds < 0, 1);
    EXPECT_EQ_U(-result.last_skew_seconds, 30);
}

/* the alarm-latch design: the latch must survive enter_discovery()'s
 * full model wipe on a reconnect, and land back on the same zone once
 * discovery repopulates it -- with honest provenance (D7): a seeded value
 * must never look like a live event this session actually witnessed. */
static void test_alarm_latch_survives_rediscovery(void)
{
    ats_panel_session_t s;
    mock_panel_t mock;
    wire_buf_t to_panel;
    ats_framer_t client_rx;
    frame_ctx_t fc;
    state_log_t log;
    setup(&s, &mock, &to_panel, &client_rx, &fc, &log);

    ats_panel_session_start(&s, fc.now_ms);
    pump(&mock, &to_panel, &client_rx);
    run_until(&s, &fc, &mock, &to_panel, &client_rx, ATS_PANEL_READY, 50, 90000);
    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_READY);

    /* Zone 1 is the mock's only discovered zone. Latch it exactly as a real
     * live 0x00 would (ats_panel_events.c's own apply_event_to_model()
     * path), not through the seed API -- this is the "this session actually
     * saw it" case the seed must not counterfeit. */
    EXPECT(ats_model_set_zone_alarm(&s.model, 1, true, fc.now_ms));
    ats_model_zone_t *z = ats_model_find_zone(&s.model, 1);
    EXPECT(z != NULL);
    if (z) {
        EXPECT(z->alarm);
    }

    /* Force a reconnect the same way test_liveness_and_reconnect_after_real_silence
     * does -- silence past the liveness threshold, then let it recover. */
    mock_panel_set_silent(&mock, true);
    run_until(&s, &fc, &mock, &to_panel, &client_rx, ATS_PANEL_BACKOFF, 200, 40000);
    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_BACKOFF);

    mock_panel_set_silent(&mock, false);
    run_until(&s, &fc, &mock, &to_panel, &client_rx, ATS_PANEL_READY, 200, 90000);
    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_READY);
    EXPECT_EQ_U(mock.login_ok_count, 2);
    EXPECT_EQ_U(mock.ui_control_count, 2);

    /* The model itself was wiped and rebuilt in between (a fresh
     * ats_model_zone_t at the same address, in this mock's single-zone
     * table) -- the latch is what carried the alarm across that. */
    z = ats_model_find_zone(&s.model, 1);
    EXPECT(z != NULL);
    if (z) {
        EXPECT(z->alarm); /* D8 -- survived the model wipe */
        EXPECT_EQ_U(z->alarm_since_ms, 0); /* seeded, not witnessed this session -- D7 */
        EXPECT(z->source != ATS_MODEL_SOURCE_EVENT); /* never counterfeit live provenance for a seed */
    }
}

/* D8's own zero-count guard (the project's "treat any zero count as
 * retryable" applied to the latch): a latch seeded via
 * ats_panel_session_set_latch() BEFORE the very first discovery has ever
 * completed must survive enter_discovery()'s first run, not be wiped by a
 * from_model() snapshot of the still-empty model. Zone 5 is deliberately
 * NOT in the mock's table (only zone 1 exists) -- this test only cares
 * whether the pre-seeded latch itself survives, not whether it gets applied
 * to a matching zone. */
static void test_alarm_latch_seed_before_first_discovery_not_overwritten(void)
{
    ats_panel_session_t s;
    mock_panel_t mock;
    wire_buf_t to_panel;
    ats_framer_t client_rx;
    frame_ctx_t fc;
    state_log_t log;
    setup(&s, &mock, &to_panel, &client_rx, &fc, &log);

    ats_alarm_latch_t preseed;
    ats_alarm_latch_clear(&preseed);
    ats_alarm_latch_put(&preseed, 5, true);
    ats_panel_session_set_latch(&s, &preseed);
    EXPECT_EQ_U(s.model.zone_count, 0); /* fresh init -- the guard's precondition */

    ats_panel_session_start(&s, fc.now_ms);
    pump(&mock, &to_panel, &client_rx);
    run_until(&s, &fc, &mock, &to_panel, &client_rx, ATS_PANEL_READY, 50, 90000);
    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_READY);

    /* Without the guard, enter_discovery() would have rebuilt s->latch from
     * the still-empty model (zone_count==0 at that point) via
     * ats_alarm_latch_from_model(), silently discarding the pre-seeded
     * zone 5 before it ever got a chance to apply. */
    const ats_alarm_latch_t *latch = ats_panel_session_get_latch(&s);
    EXPECT_EQ_U(latch->count, 1);
    EXPECT(ats_alarm_latch_contains(latch, 5));
}

/* Build plan D9: the operator recovery path clears .alarm on every zone
 * currently in the model AND empties the latch, so a wrong latch does not
 * come back on the next rediscovery either. */
static void test_clear_latch_empties_model_and_latch(void)
{
    ats_panel_session_t s;
    mock_panel_t mock;
    wire_buf_t to_panel;
    ats_framer_t client_rx;
    frame_ctx_t fc;
    state_log_t log;
    setup(&s, &mock, &to_panel, &client_rx, &fc, &log);

    ats_panel_session_start(&s, fc.now_ms);
    pump(&mock, &to_panel, &client_rx);
    run_until(&s, &fc, &mock, &to_panel, &client_rx, ATS_PANEL_READY, 50, 90000);
    EXPECT_EQ_U(ats_panel_session_get_state(&s), ATS_PANEL_READY);

    EXPECT(ats_model_set_zone_alarm(&s.model, 1, true, fc.now_ms));
    ats_model_zone_t *z = ats_model_find_zone(&s.model, 1);
    EXPECT(z != NULL && z->alarm);

    ats_panel_session_clear_latch(&s);

    z = ats_model_find_zone(&s.model, 1);
    EXPECT(z != NULL);
    if (z) {
        EXPECT(!z->alarm);
    }
    EXPECT_EQ_U(ats_panel_session_get_latch(&s)->count, 0);
}

int main(void)
{
    test_reaches_ready();
    test_ui_control_exact_frame_and_address();
    test_ui_control_retries_then_continues();
    test_ui_control_three_timeouts_enter_backoff();
    test_event_between_ui_control_and_node_type_is_drained();
    test_poll_now_zeroes_due_times();
    test_survives_silence_within_liveness_window();
    test_liveness_and_reconnect_after_real_silence();
    test_clock_sync_measures_skew_through_real_dispatch();
    test_alarm_latch_survives_rediscovery();
    test_alarm_latch_seed_before_first_discovery_not_overwritten();
    test_clear_latch_empties_model_and_latch();
    return test_summary("test_panel_session");
}
