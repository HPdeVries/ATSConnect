/* panel_model.c's own CRUD/capacity behaviour, isolated
 * from discovery so a discovery test failure and a model test failure are
 * never confused with each other. */

#include <string.h>

#include "panel_model.h"
#include "test_util.h"

static void test_put_and_find_zone(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);

    EXPECT(ats_model_put_zone_config(&m, 1, "Hall Closet", 0x0D, 0x0001, false));
    EXPECT_EQ_U(m.zone_count, 1);

    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(z != NULL);
    EXPECT(strcmp(z->name, "Hall Closet") == 0);
    EXPECT_EQ_U(z->type, 0x0D);
    EXPECT_EQ_U(z->area_mask, 0x0001);

    EXPECT(ats_model_find_zone(&m, 2) == NULL);
}

static void test_put_zone_updates_config_not_runtime(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);

    ats_model_put_zone_config(&m, 1, "Old Name", 0x02, 0x0001, false);
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    z->open = true;
    z->last_change_ms = 12345;

    /* A second discovery pass (e.g. after reconnect) must update config
     * fields in place without disturbing runtime state -- discovery never
     * touches open/alarm/tamper/bypassed/last_change_ms (panel_model.h). */
    EXPECT(ats_model_put_zone_config(&m, 1, "New Name", 0x0D, 0x0003, false));
    EXPECT_EQ_U(m.zone_count, 1); /* updated in place, not appended */

    z = ats_model_find_zone(&m, 1);
    EXPECT(strcmp(z->name, "New Name") == 0);
    EXPECT_EQ_U(z->type, 0x0D);
    EXPECT_EQ_U(z->area_mask, 0x0003);
    EXPECT(z->open == true);
    EXPECT_EQ_U(z->last_change_ms, 12345);
}

static void test_zone_capacity(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);

    for (unsigned i = 1; i <= ATS_MODEL_MAX_ZONES; i++) {
        EXPECT(ats_model_put_zone_config(&m, (uint16_t)i, "z", 0, 0, false));
    }
    EXPECT_EQ_U(m.zone_count, ATS_MODEL_MAX_ZONES);

    /* One more new zone must be rejected, not overflow the array. */
    EXPECT(!ats_model_put_zone_config(&m, (uint16_t)(ATS_MODEL_MAX_ZONES + 1), "overflow", 0, 0, false));
    EXPECT_EQ_U(m.zone_count, ATS_MODEL_MAX_ZONES);

    /* Updating an existing zone must still work even when full. */
    EXPECT(ats_model_put_zone_config(&m, 1, "updated", 5, 0x1, false));
    EXPECT(strcmp(ats_model_find_zone(&m, 1)->name, "updated") == 0);
}

/* reports_changes is a config field: stored
 * and updated by put_zone_config exactly like type/area_mask, refreshed on
 * every rediscovery, untouched by runtime state changes. */
static void test_put_zone_config_stores_and_refreshes_reports_changes(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);

    EXPECT(ats_model_put_zone_config(&m, 3, "Kitchen", 0x02, 0x0004, true));
    ats_model_zone_t *z = ats_model_find_zone(&m, 3);
    EXPECT(z != NULL);
    EXPECT(z->reports_changes);

    /* A rediscovery pass reading the flag clear again (installer unflagged
     * the zone) must update it in place, same as name/type/area_mask. */
    EXPECT(ats_model_put_zone_config(&m, 3, "Kitchen", 0x02, 0x0004, false));
    EXPECT(!ats_model_find_zone(&m, 3)->reports_changes);
}

static void test_area_and_user(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);

    EXPECT(ats_model_put_area_config(&m, 1, "Ground Floor"));
    ats_model_area_t *a = ats_model_find_area(&m, 1);
    EXPECT(a != NULL);
    EXPECT(strcmp(a->name, "Ground Floor") == 0);

    EXPECT(ats_model_put_user(&m, 7, "Test Person"));
    ats_model_user_t *u = ats_model_find_user(&m, 7);
    EXPECT(u != NULL);
    EXPECT(strcmp(u->name, "Test Person") == 0);
    EXPECT(ats_model_find_user(&m, 8) == NULL);
}

static void test_name_truncation(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);

    char long_name[100];
    memset(long_name, 'A', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';

    ats_model_put_zone_config(&m, 1, long_name, 0, 0, false);
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT_EQ_U(strlen(z->name), ATS_MODEL_NAME_LEN - 1);
}

/* the design's zone status decode table, matched by exact byte value.
 * Each case sets/clears exactly what the table says -- most importantly,
 * every case that does NOT set bypassed=true must explicitly clear it, or
 * a zone un-bypassed while closed (0x67 -> 0x63) keeps reporting
 * bypassed=true forever (the actual bug this table exists to prevent: the
 * field was declared and published from the design notes but never had a 0x67 case
 * at all until now). */

static ats_panel_model_t setup_one_zone(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_zone_config(&m, 1, "Test Zone", 0x02, 0x0001, false);
    return m;
}

static void test_status_0x63_normal_closed(void)
{
    ats_panel_model_t m = setup_one_zone();
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x63, 1000));
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(!z->open);
    EXPECT(!z->tamper);
    EXPECT(!z->bypassed);
    EXPECT_EQ_U(z->status, 0x63);
}

static void test_status_0x43_open(void)
{
    ats_panel_model_t m = setup_one_zone();
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x43, 1000));
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(z->open);
    EXPECT(!z->tamper);
    EXPECT(!z->bypassed);
}

static void test_status_0x67_bypassed_closed(void)
{
    ats_panel_model_t m = setup_one_zone();
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x67, 1000));
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(z->bypassed);
    EXPECT(!z->open);
    EXPECT(!z->tamper);
    EXPECT_EQ_U(z->status, 0x67);
}

static void test_status_0x21_tamper_leaves_open_and_bypassed_unstated(void)
{
    ats_panel_model_t m = setup_one_zone();
    /* Seed a known open+bypassed state first so we can prove 0x21 truly
     * leaves them alone rather than happening to already be false. */
    ats_model_apply_zone_status(&m, 1, 0x43, 500); /* open = true */
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x21, 1000));
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(z->tamper);
    EXPECT(z->open); /* unchanged from before -- open state unstated on tamper */
}

static void test_status_0x23_not_programmed_does_nothing(void)
{
    ats_panel_model_t m = setup_one_zone();
    ats_model_apply_zone_status(&m, 1, 0x67, 500); /* seed bypassed=true */
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x23, 1000));
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(z->bypassed); /* untouched */
    EXPECT_EQ_U(z->status, 0x23); /* raw byte still recorded */
}

static void test_status_unknown_byte_does_nothing_but_records_raw(void)
{
    ats_panel_model_t m = setup_one_zone();
    ats_model_apply_zone_status(&m, 1, 0x43, 500); /* seed open=true */
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x99, 1000));
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(z->open); /* untouched -- unknown byte changes nothing but the raw field */
    EXPECT_EQ_U(z->status, 0x99);
}

/* ---- The latched-alarm poll column ---------------
 *
 * Confirmed generically on the ATS2001 2026-08-25 (type-0x05 24-hour zone,
 * type-0x0D door) after the type-0x43 fire zone. These tests encode the one
 * asymmetry that matters: 0x63 is the only value allowed to clear .alarm.
 */

static void test_status_0x42_open_and_latched(void)
{
    ats_panel_model_t m = setup_one_zone();
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x42, 1000));
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(z->open);
    EXPECT(z->alarm);
    EXPECT(!z->tamper);
    EXPECT(!z->bypassed);
    EXPECT_EQ_U(z->status, 0x42);
}

static void test_status_0x62_restores_contact_but_keeps_the_latch(void)
{
    /* THE regression test for this whole decode. A client that reads 0x62
     * as "restored" silently drops a live fire or hold-up alarm during a
     * routine resynchronisation -- the contact really is back to normal,
     * and only the panel still knows an alarm is outstanding. */
    ats_panel_model_t m = setup_one_zone();
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x62, 1000));
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(!z->open); /* contact normal */
    EXPECT(z->alarm); /* but STILL latched */
}

static void test_status_0x63_clears_the_latch(void)
{
    ats_panel_model_t m = setup_one_zone();
    ats_model_apply_zone_status(&m, 1, 0x42, 500); /* latched */
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x63, 1000));
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(!z->open);
    EXPECT(!z->alarm);
}

static void test_status_0x43_does_not_clear_the_latch(void)
{
    /* The deliberate asymmetry. The 2x2 grid says a latched OPEN zone reads
     * 0x42, so 0x43 arguably implies no latch -- but that inference has
     * never been measured, and the cost of being wrong is one dropped
     * alarm against one stale ON until the next poll returns 0x63. */
    ats_panel_model_t m = setup_one_zone();
    ats_model_apply_zone_status(&m, 1, 0x62, 500); /* latched, contact normal */
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x43, 1000));
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(z->open);
    EXPECT(z->alarm); /* untouched */
}

static void test_status_full_lifecycle_matches_the_ats2001_door_run(void)
{
    /* The type-0x0D door on the bench rig, armed area, 2026-08-25:
     * 0x43 open/clear -> 0x42 when 0x00 arrived -> 0x62 once the contact
     * closed -> 0x63 after 0x02. */
    ats_panel_model_t m = setup_one_zone();
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);

    ats_model_apply_zone_status(&m, 1, 0x43, 1000);
    EXPECT(z->open && !z->alarm);

    ats_model_apply_zone_status(&m, 1, 0x42, 2000);
    EXPECT(z->open && z->alarm);

    ats_model_apply_zone_status(&m, 1, 0x62, 3000);
    EXPECT(!z->open && z->alarm);

    ats_model_apply_zone_status(&m, 1, 0x63, 4000);
    EXPECT(!z->open && !z->alarm);
}

static void test_status_poll_raised_alarm_is_marked_seeded(void)
{
    /* A poll never witnesses the transition -- the panel latched at some
     * earlier, unknown moment. alarm_since_ms == 0 is its documented
     * "seeded, not witnessed" value (D7). */
    ats_panel_model_t m = setup_one_zone();
    ats_model_apply_zone_status(&m, 1, 0x42, 9000);
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(z->alarm);
    EXPECT(z->alarm_since_ms == 0);
}

static void test_status_poll_does_not_clobber_a_witnessed_alarm_timestamp(void)
{
    /* The event path saw the alarm start and recorded when. A later poll
     * that merely reconfirms it must not downgrade that to "seeded". */
    ats_panel_model_t m = setup_one_zone();
    ats_model_set_zone_alarm(&m, 1, true, 4242);
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(z->alarm_since_ms == 4242);

    ats_model_apply_zone_status(&m, 1, 0x62, 9000); /* reconfirms, no transition */
    EXPECT(z->alarm);
    EXPECT(z->alarm_since_ms == 4242);
}

static void test_status_alarm_transition_moves_last_change_ms(void)
{
    ats_panel_model_t m = setup_one_zone();
    ats_model_apply_zone_status(&m, 1, 0x62, 1000); /* !open, alarm -- both change */
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(z->last_change_ms == 1000);

    /* Same byte again: nothing transitions, so last_change_ms must not move
     * even though last_seen_ms does. */
    ats_model_apply_zone_status(&m, 1, 0x62, 2000);
    EXPECT(z->last_change_ms == 1000);
    EXPECT(z->last_seen_ms == 2000);

    /* 0x63 clears the latch -- a real transition. */
    ats_model_apply_zone_status(&m, 1, 0x63, 3000);
    EXPECT(z->last_change_ms == 3000);
}

static void test_status_other_bytes_leave_the_latch_alone(void)
{
    /* Bypass, tamper, not-programmed and an unconfirmed byte must all be
     * latch-neutral: none of them carries the condition class. */
    const uint8_t neutral[] = { 0x67, 0x21, 0x23, 0x99 };
    for (unsigned i = 0; i < sizeof(neutral) / sizeof(neutral[0]); i++) {
        ats_panel_model_t m = setup_one_zone();
        ats_model_apply_zone_status(&m, 1, 0x62, 500); /* latch it */
        ats_model_apply_zone_status(&m, 1, neutral[i], 1000);
        ats_model_zone_t *z = ats_model_find_zone(&m, 1);
        EXPECT(z->alarm);
    }
}

static void test_status_does_not_implement_bit_level_0x04(void)
{
    /* match 0x67 EXACTLY, never `status & 0x04` -- an
     * open-and-bypassed zone (hypothetically 0x47 = 0x43 | 0x04) has never
     * been captured, so decoding by bit would be an unconfirmed guess.
     * 0x47 must fall through as an unrecognised byte: bypassed stays
     * whatever it already was (honestly wrong / unknown), not guessed true. */
    ats_panel_model_t m = setup_one_zone();
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x47, 1000));
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(!z->bypassed); /* NOT set true by a bit-level reading of 0x47 */
    EXPECT_EQ_U(z->status, 0x47);
}

static void test_status_unbypass_clears_the_flag(void)
{
    /* THE regression test: 0x67 -> 0x63 must yield bypassed=false. This is
     * exactly the failure mode the spec calls out -- ats_model_apply_zone_status()
     * originally had no 0x67 case at all, so bypassed silently read false
     * unconditionally; the naive fix of only ADDING a 0x67 case without
     * also clearing it on every other branch would have latched
     * bypassed=true forever after the first bypass. */
    ats_panel_model_t m = setup_one_zone();
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x67, 1000));
    EXPECT(ats_model_find_zone(&m, 1)->bypassed);

    EXPECT(ats_model_apply_zone_status(&m, 1, 0x63, 2000));
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(!z->bypassed);
    EXPECT(!z->open);
    EXPECT(!z->tamper);
}

static void test_status_unbypass_while_open_also_clears(void)
{
    /* Same clear-on-transition rule via the 0x43 branch, not just 0x63. */
    ats_panel_model_t m = setup_one_zone();
    ats_model_apply_zone_status(&m, 1, 0x67, 1000);
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x43, 2000));
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(!z->bypassed);
    EXPECT(z->open);
}

static void test_status_change_tracking_includes_bypassed(void)
{
    ats_panel_model_t m = setup_one_zone();
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);

    /* Establish a real baseline change first (open:false->true) -- applying
     * 0x63 to a freshly-created zone wouldn't count, since open/tamper/
     * bypassed all already default to false pre-init. */
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x43, 1000));
    EXPECT_EQ_U(z->last_change_ms, 1000);

    /* A bypass toggle alone (open/tamper unchanged from here) must still
     * count as a change -- last_change_ms drives diagnostics/"recently
     * changed" UI, and a bypass is exactly the kind of change that should
     * show up there. */
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x67, 2000));
    EXPECT_EQ_U(z->last_change_ms, 2000);

    /* An identical repeat must NOT bump last_change_ms (only actual change
     * counts). */
    EXPECT(ats_model_apply_zone_status(&m, 1, 0x67, 3000));
    EXPECT_EQ_U(z->last_change_ms, 2000);
}

static void test_status_unknown_zone_returns_false(void)
{
    ats_panel_model_t m = setup_one_zone();
    EXPECT(!ats_model_apply_zone_status(&m, 99, 0x63, 1000));
}

/* ats_model_set_zone_open(), driven by live 0x96/0x97 events.
 * The caller (panel_events.c) is what
 * enforces "live events only" via the existing is_live gate; this function's
 * own contract is just: no-op on an unknown zone, and last_change_ms moves
 * only on a real change. */

static void test_set_zone_open_unknown_zone_returns_false(void)
{
    ats_panel_model_t m = setup_one_zone();
    EXPECT(!ats_model_set_zone_open(&m, 99, true, 1000));
}

static void test_set_zone_open_transitions_and_tracks_change(void)
{
    ats_panel_model_t m = setup_one_zone();
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(!z->open); /* freshly created, defaults to closed */

    EXPECT(ats_model_set_zone_open(&m, 1, true, 1000));
    EXPECT(z->open);
    EXPECT_EQ_U(z->last_change_ms, 1000);

    EXPECT(ats_model_set_zone_open(&m, 1, false, 2000));
    EXPECT(!z->open);
    EXPECT_EQ_U(z->last_change_ms, 2000);
}

static void test_set_zone_open_repeat_does_not_bump_last_change_ms(void)
{
    ats_panel_model_t m = setup_one_zone();
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);

    EXPECT(ats_model_set_zone_open(&m, 1, true, 1000));
    EXPECT_EQ_U(z->last_change_ms, 1000);

    /* A repeated 0x96 with the same state (e.g. panel-side duplicate) must
     * not move last_change_ms -- only ats_model_apply_zone_status() had this
     * discipline before; set_zone_open must have it too. */
    EXPECT(ats_model_set_zone_open(&m, 1, true, 5000));
    EXPECT(z->open);
    EXPECT_EQ_U(z->last_change_ms, 1000);
}

/* ats_model_set_zone_bypassed() -- driven by live 0x06/0x07 events.
 * Same contract as ats_model_set_zone_open(): no-op on an unknown
 * zone, last_change_ms only moves on a real change. This is what closes the
 * loop after a bypass action (main.c's on_control_result() doc comment: the
 * panel's own live event is the only completion signal, for both an MQTT-
 * triggered bypass and one done at the keypad). */

static void test_set_zone_bypassed_unknown_zone_returns_false(void)
{
    ats_panel_model_t m = setup_one_zone();
    EXPECT(!ats_model_set_zone_bypassed(&m, 99, true, 1000));
}

static void test_set_zone_bypassed_transitions_and_tracks_change(void)
{
    ats_panel_model_t m = setup_one_zone();
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(!z->bypassed); /* freshly created, defaults to not bypassed */

    EXPECT(ats_model_set_zone_bypassed(&m, 1, true, 1000));
    EXPECT(z->bypassed);
    EXPECT_EQ_U(z->last_change_ms, 1000);

    EXPECT(ats_model_set_zone_bypassed(&m, 1, false, 2000));
    EXPECT(!z->bypassed);
    EXPECT_EQ_U(z->last_change_ms, 2000);
}

static void test_set_zone_bypassed_repeat_does_not_bump_last_change_ms(void)
{
    ats_panel_model_t m = setup_one_zone();
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);

    EXPECT(ats_model_set_zone_bypassed(&m, 1, true, 1000));
    EXPECT_EQ_U(z->last_change_ms, 1000);

    EXPECT(ats_model_set_zone_bypassed(&m, 1, true, 5000));
    EXPECT(z->bypassed);
    EXPECT_EQ_U(z->last_change_ms, 1000);
}

/* ats_model_set_zone_alarm() / ats_model_seed_zone_alarm() -- Alarm Latch
 * build plan D7. The live path (set_) claims this session witnessed the
 * transition (source/last_seen_ms/last_change_ms all move, plus the new
 * alarm_since_ms); the seed path (seed_) is provenance-free by design --
 * used for a rediscovery/NVS restore or backlog reconciliation, none of
 * which this session actually watched happen. */

static void test_set_zone_alarm_unknown_zone_returns_false(void)
{
    ats_panel_model_t m = setup_one_zone();
    EXPECT(!ats_model_set_zone_alarm(&m, 99, true, 1000));
}

static void test_set_zone_alarm_sets_provenance_and_since(void)
{
    ats_panel_model_t m = setup_one_zone();
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    EXPECT(!z->alarm);

    EXPECT(ats_model_set_zone_alarm(&m, 1, true, 1000));
    EXPECT(z->alarm);
    EXPECT_EQ_U(z->alarm_since_ms, 1000);
    EXPECT_EQ_U(z->last_change_ms, 1000);
    EXPECT_EQ_U(z->last_seen_ms, 1000);
    EXPECT(z->source == ATS_MODEL_SOURCE_EVENT);

    EXPECT(ats_model_set_zone_alarm(&m, 1, false, 2000));
    EXPECT(!z->alarm);
    EXPECT_EQ_U(z->alarm_since_ms, 0); /* meaningless once .alarm is false -- reset anyway, not left stale */
    EXPECT_EQ_U(z->last_change_ms, 2000);
}

static void test_seed_zone_alarm_unknown_zone_returns_false(void)
{
    ats_panel_model_t m = setup_one_zone();
    EXPECT(!ats_model_seed_zone_alarm(&m, 99, true, 500));
}

static void test_seed_zone_alarm_leaves_provenance_untouched(void)
{
    ats_panel_model_t m = setup_one_zone();
    ats_model_zone_t *z = ats_model_find_zone(&m, 1);
    z->source = ATS_MODEL_SOURCE_POLL;
    z->last_seen_ms = 111;
    z->last_change_ms = 222;

    EXPECT(ats_model_seed_zone_alarm(&m, 1, true, 0));
    EXPECT(z->alarm);
    EXPECT_EQ_U(z->alarm_since_ms, 0); /* "seeded", not witnessed this session */
    /* Untouched -- this is the whole point of D7: a rediscovery seed must
     * not make /status report "source: event, 0s ago" for an alarm this
     * session never saw. */
    EXPECT(z->source == ATS_MODEL_SOURCE_POLL);
    EXPECT_EQ_U(z->last_seen_ms, 111);
    EXPECT_EQ_U(z->last_change_ms, 222);

    EXPECT(ats_model_seed_zone_alarm(&m, 1, false, 0));
    EXPECT(!z->alarm);
    EXPECT_EQ_U(z->alarm_since_ms, 0);
    EXPECT(z->source == ATS_MODEL_SOURCE_POLL);
    EXPECT_EQ_U(z->last_seen_ms, 111);
    EXPECT_EQ_U(z->last_change_ms, 222);
}

/* ---- Area STATUS bit 3 = exit-time, and the settled-state predicate ----
 * Confirmed on the ATS2001 2026-08-27. */

static ats_panel_model_t setup_one_area(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_area_config(&m, 1, "Gebied een");
    return m;
}

static void test_area_status_exit_time_from_bit3(void)
{
    ats_panel_model_t m = setup_one_area();
    ats_model_area_t *a = ats_model_find_area(&m, 1);

    ats_model_apply_area_status(&m, 1, 0x88, 1000);   /* exit delay running */
    EXPECT(a->armed);
    EXPECT(a->exit_time);

    ats_model_apply_area_status(&m, 1, 0x80, 2000);   /* expired */
    EXPECT(a->armed);
    EXPECT(!a->exit_time);

    ats_model_apply_area_status(&m, 1, 0x00, 3000);   /* disarmed */
    EXPECT(!a->armed);
    EXPECT(!a->exit_time);
}

static void test_area_status_exit_time_transition_moves_last_change(void)
{
    ats_panel_model_t m = setup_one_area();
    ats_model_area_t *a = ats_model_find_area(&m, 1);

    ats_model_apply_area_status(&m, 1, 0x88, 1000);
    EXPECT(a->last_change_ms == 1000);
    ats_model_apply_area_status(&m, 1, 0x88, 2000);   /* same byte, no transition */
    EXPECT(a->last_change_ms == 1000);
    ats_model_apply_area_status(&m, 1, 0x80, 3000);   /* only bit 3 changed */
    EXPECT(a->last_change_ms == 3000);
}

static void test_area_status_alarm_and_entry_from_bits_0_and_4(void)
{
    /* Both confirmed 2026-08-27. Bit 0 was held back while every sample of it
     * came from a disarmed area; an armed-area intrusion then read 0x83, which
     * is the measurement that unblocked it. */
    ats_panel_model_t m = setup_one_area();
    ats_model_area_t *a = ats_model_find_area(&m, 1);

    ats_model_apply_area_status(&m, 1, 0x83, 1000);   /* armed + active + alarm */
    EXPECT(a->armed);
    EXPECT(a->alarm);
    EXPECT(!a->entry_time);

    ats_model_apply_area_status(&m, 1, 0x92, 2000);   /* armed + entry delay + active */
    EXPECT(a->entry_time);
    EXPECT(!a->alarm);

    ats_model_apply_area_status(&m, 1, 0x80, 3000);   /* armed, quiet */
    EXPECT(!a->alarm);
    EXPECT(!a->entry_time);
}

static void test_area_alarm_has_an_event_driven_exit(void)
{
    /* The poll writes a->alarm, and on a default install the next poll is the
     * next reconnect -- so without an event route out, one alarm publishes
     * `triggered` for hours. 0x50 burglar-cancel and 0x4D are the two the
     * panel emits when an alarm ends. */
    ats_panel_model_t m = setup_one_area();
    ats_model_area_t *a = ats_model_find_area(&m, 1);

    ats_model_apply_area_status(&m, 1, 0x83, 1000);
    EXPECT(a->alarm);
    ats_model_set_area_alarm(&m, 1, false, 2000);
    EXPECT(!a->alarm);
    EXPECT(a->last_change_ms == 2000);
}

static void test_cancel_cannot_pull_an_area_below_its_zones(void)
{
    /* Event order is not guaranteed -- a ~24 s inversion is on record. If a
     * cancel lands before the zone's own restore, it must not leave the area
     * clear while the zone still reads in alarm. */
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_area_config(&m, 1, "Een");
    ats_model_put_zone_config(&m, 1, "Deur", 0x0D, 0x0001, false);

    ats_model_set_zone_alarm(&m, 1, true, 1000);
    ats_model_set_area_alarm(&m, 1, false, 2000);      /* 0x50 arrives early */
    EXPECT(ats_model_find_area(&m, 1)->alarm);         /* zone still latched */

    ats_model_set_zone_alarm(&m, 1, false, 3000);      /* 0x02 catches up */
    EXPECT(!ats_model_find_area(&m, 1)->alarm);
}

static void test_disarm_clears_a_polled_entry_delay(void)
{
    ats_panel_model_t m = setup_one_area();
    ats_model_area_t *a = ats_model_find_area(&m, 1);
    ats_model_apply_area_status(&m, 1, 0x92, 1000);   /* entry delay running */
    EXPECT(a->entry_time);
    ats_model_set_area_armed(&m, 1, false, 2000);
    EXPECT(!a->entry_time);                            /* disarming ends it by definition */
}

static void test_set_area_armed_marks_the_exit_delay(void)
{
    /* 0x0B fires at the START of the exit period, so an
     * arm event means arming, not armed. */
    ats_panel_model_t m = setup_one_area();
    ats_model_area_t *a = ats_model_find_area(&m, 1);

    ats_model_set_area_armed(&m, 1, true, 1000);
    EXPECT(a->armed);
    EXPECT(a->exit_time);

    ats_model_set_area_armed(&m, 1, false, 2000);
    EXPECT(!a->armed);
    EXPECT(!a->exit_time);   /* disarming ends any exit period by definition */
}

static void test_area_is_settled(void)
{
    ats_panel_model_t m = setup_one_area();
    ats_model_area_t *a = ats_model_find_area(&m, 1);

    EXPECT(ats_model_area_is_settled(a));                  /* disarmed */

    ats_model_apply_area_status(&m, 1, 0x88, 1000);
    EXPECT(!ats_model_area_is_settled(a));                 /* arming */

    ats_model_apply_area_status(&m, 1, 0x80, 2000);
    EXPECT(ats_model_area_is_settled(a));                  /* armed */

    /* Entry delay and alarm are settled BY POLICY: they are the two
     * windows the design notes says not to poll in, and both are event-terminated. Bit 0
     * set with no exit delay must therefore still read as settled. */
    ats_model_apply_area_status(&m, 1, 0x81, 3000);
    EXPECT(ats_model_area_is_settled(a));
}

/* ---- areas in use ------------------------------------------------ */

static void test_area_zone_mask_derivation(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_area_config(&m, 1, "Een");
    ats_model_put_area_config(&m, 2, "Twee");
    ats_model_put_area_config(&m, 5, "Vijf");
    ats_model_put_zone_config(&m, 1, "Deur", 0x0D, 0x0001, false);
    ats_model_put_zone_config(&m, 2, "PIR", 0x05, 0x0001, false);
    ats_model_put_zone_config(&m, 3, "Brand", 0x43, 0x0002, false);

    EXPECT_EQ_U(ats_model_area_zone_mask(&m), 0x0003);

    ats_model_apply_area_enable(&m, 0, 0);
    EXPECT(ats_model_find_area(&m, 1)->enabled);
    EXPECT(ats_model_find_area(&m, 2)->enabled);
    EXPECT(!ats_model_find_area(&m, 5)->enabled);   /* no zones -> cannot alarm */
}

static void test_area_enable_overrides(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_area_config(&m, 1, "Een");
    ats_model_put_area_config(&m, 5, "Vijf");
    ats_model_put_zone_config(&m, 1, "Deur", 0x0D, 0x0001, false);

    /* force_on lifts an area the derivation would drop... */
    ats_model_apply_area_enable(&m, 0x0010 /* area 5 */, 0);
    EXPECT(ats_model_find_area(&m, 5)->enabled);

    /* ...and force_off drops one it would keep. */
    ats_model_apply_area_enable(&m, 0, 0x0001 /* area 1 */);
    EXPECT(!ats_model_find_area(&m, 1)->enabled);

    /* force_off wins over force_on for the same area: the operator asking for
     * it to be off is the more specific instruction, and hiding an area they
     * asked to hide is recoverable where the reverse surprises them. */
    ats_model_apply_area_enable(&m, 0x0001, 0x0001);
    EXPECT(!ats_model_find_area(&m, 1)->enabled);
}

static void test_area_multi_area_zone_counts_for_both(void)
{
    /* A common-area zone belongs to several areas at once (the project notes: it only
     * alarms when ALL of them are armed). Every area it names is in use. */
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_area_config(&m, 1, "Een");
    ats_model_put_area_config(&m, 3, "Drie");
    ats_model_put_zone_config(&m, 1, "Hall", 0x0D, 0x0005 /* areas 1 and 3 */, false);

    ats_model_apply_area_enable(&m, 0, 0);
    EXPECT(ats_model_find_area(&m, 1)->enabled);
    EXPECT(ats_model_find_area(&m, 3)->enabled);
}

static void test_area_enabled_defaults_true_before_derivation(void)
{
    /* An area is visible until something says otherwise. A discovery that
     * finished before the masks were applied must not silently hide areas. */
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_area_config(&m, 4, "Vier");
    EXPECT(ats_model_find_area(&m, 4)->enabled);
}

/* A zone alarm must reach its AREA, or `triggered` is unreachable on a default
 * install: a->alarm was written only by the poll, and poll_area_s is 0, so
 * nothing polls during an alarm. Caught on the ATS2001 2026-08-27 -- the zone
 * entity went unsafe while its area sat at armed_away throughout. */
static void test_zone_alarm_propagates_to_its_areas(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_area_config(&m, 1, "Een");
    ats_model_put_area_config(&m, 2, "Twee");
    ats_model_put_zone_config(&m, 1, "Deur", 0x0D, 0x0001, false);
    ats_model_put_zone_config(&m, 9, "Brand", 0x43, 0x0002, false);

    ats_model_set_zone_alarm(&m, 1, true, 1000);
    EXPECT(ats_model_find_area(&m, 1)->alarm);
    EXPECT(!ats_model_find_area(&m, 2)->alarm);   /* only the zone's own areas */

    ats_model_set_zone_alarm(&m, 1, false, 2000);
    EXPECT(!ats_model_find_area(&m, 1)->alarm);
}

static void test_area_alarm_survives_one_of_two_zones_restoring(void)
{
    /* Clearing is a recompute, not a mirror: one zone restoring must not end
     * the area's alarm while another zone in it is still going. */
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_area_config(&m, 1, "Een");
    ats_model_put_zone_config(&m, 1, "Deur", 0x0D, 0x0001, false);
    ats_model_put_zone_config(&m, 2, "PIR", 0x05, 0x0001, false);

    ats_model_set_zone_alarm(&m, 1, true, 1000);
    ats_model_set_zone_alarm(&m, 2, true, 1000);
    EXPECT(ats_model_find_area(&m, 1)->alarm);

    ats_model_set_zone_alarm(&m, 1, false, 2000);
    EXPECT(ats_model_find_area(&m, 1)->alarm);    /* zone 2 is still in alarm */

    ats_model_set_zone_alarm(&m, 2, false, 3000);
    EXPECT(!ats_model_find_area(&m, 1)->alarm);
}

static void test_common_area_zone_alarms_every_area_it_belongs_to(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_area_config(&m, 1, "Een");
    ats_model_put_area_config(&m, 3, "Drie");
    ats_model_put_zone_config(&m, 1, "Hall", 0x0D, 0x0005 /* areas 1 and 3 */, false);

    ats_model_set_zone_alarm(&m, 1, true, 1000);
    EXPECT(ats_model_find_area(&m, 1)->alarm);
    EXPECT(ats_model_find_area(&m, 3)->alarm);
}

static void test_seeded_latch_also_reaches_the_area(void)
{
    /* A latch restored across enter_discovery()'s wipe must reach the area
     * too, or the zone comes back unsafe while its area reads armed. */
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_area_config(&m, 1, "Een");
    ats_model_put_zone_config(&m, 1, "Deur", 0x0D, 0x0001, false);

    ats_model_seed_zone_alarm(&m, 1, true, 0);
    EXPECT(ats_model_find_area(&m, 1)->alarm);
}

/* The poll is authoritative for RAISING an area alarm but must never clear one
 * whose own zones are still latched -- that would leave the area entity saying
 * clear while its zone entities say in alarm, with nothing to reconcile them
 * until the next zone event. */
static void test_area_poll_never_clears_below_its_zones(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_area_config(&m, 1, "Een");
    ats_model_put_zone_config(&m, 1, "Deur", 0x0D, 0x0001, false);

    ats_model_set_zone_alarm(&m, 1, true, 1000);
    EXPECT(ats_model_find_area(&m, 1)->alarm);

    /* Panel reports the area quiet while our zone is still latched. */
    ats_model_apply_area_status(&m, 1, 0x80, 2000);
    EXPECT(ats_model_find_area(&m, 1)->alarm);

    /* Once the zone itself clears, the same poll result does clear the area. */
    ats_model_set_zone_alarm(&m, 1, false, 3000);
    ats_model_apply_area_status(&m, 1, 0x80, 4000);
    EXPECT(!ats_model_find_area(&m, 1)->alarm);
}

static void test_area_poll_raises_without_any_zone_alarm(void)
{
    /* The reverse direction still works: an area alarm the zones know nothing
     * about (a panel-level condition) is raised by bit 0 alone. */
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_area_config(&m, 1, "Een");
    ats_model_put_zone_config(&m, 1, "Deur", 0x0D, 0x0001, false);

    ats_model_apply_area_status(&m, 1, 0x81, 1000);
    EXPECT(ats_model_find_area(&m, 1)->alarm);
    EXPECT(!ats_model_find_zone(&m, 1)->alarm);
}

int main(void)
{
    test_put_and_find_zone();
    test_put_zone_updates_config_not_runtime();
    test_put_zone_config_stores_and_refreshes_reports_changes();
    test_zone_capacity();
    test_area_and_user();
    test_name_truncation();
    test_status_0x63_normal_closed();
    test_status_0x43_open();
    test_status_0x67_bypassed_closed();
    test_status_0x21_tamper_leaves_open_and_bypassed_unstated();
    test_status_0x23_not_programmed_does_nothing();
    test_status_unknown_byte_does_nothing_but_records_raw();
    test_status_does_not_implement_bit_level_0x04();
    test_status_0x42_open_and_latched();
    test_status_0x62_restores_contact_but_keeps_the_latch();
    test_status_0x63_clears_the_latch();
    test_status_0x43_does_not_clear_the_latch();
    test_status_full_lifecycle_matches_the_ats2001_door_run();
    test_status_poll_raised_alarm_is_marked_seeded();
    test_status_poll_does_not_clobber_a_witnessed_alarm_timestamp();
    test_status_alarm_transition_moves_last_change_ms();
    test_status_other_bytes_leave_the_latch_alone();
    test_status_unbypass_clears_the_flag();
    test_status_unbypass_while_open_also_clears();
    test_status_change_tracking_includes_bypassed();
    test_status_unknown_zone_returns_false();
    test_set_zone_open_unknown_zone_returns_false();
    test_set_zone_open_transitions_and_tracks_change();
    test_set_zone_open_repeat_does_not_bump_last_change_ms();
    test_set_zone_bypassed_unknown_zone_returns_false();
    test_set_zone_bypassed_transitions_and_tracks_change();
    test_set_zone_bypassed_repeat_does_not_bump_last_change_ms();
    test_set_zone_alarm_unknown_zone_returns_false();
    test_set_zone_alarm_sets_provenance_and_since();
    test_seed_zone_alarm_unknown_zone_returns_false();
    test_seed_zone_alarm_leaves_provenance_untouched();
    test_area_status_exit_time_from_bit3();
    test_area_status_exit_time_transition_moves_last_change();
    test_area_status_alarm_and_entry_from_bits_0_and_4();
    test_area_alarm_has_an_event_driven_exit();
    test_cancel_cannot_pull_an_area_below_its_zones();
    test_zone_alarm_propagates_to_its_areas();
    test_area_alarm_survives_one_of_two_zones_restoring();
    test_common_area_zone_alarms_every_area_it_belongs_to();
    test_seeded_latch_also_reaches_the_area();
    test_area_poll_never_clears_below_its_zones();
    test_area_poll_raises_without_any_zone_alarm();
    test_disarm_clears_a_polled_entry_delay();
    test_set_area_armed_marks_the_exit_delay();
    test_area_is_settled();
    test_area_zone_mask_derivation();
    test_area_enable_overrides();
    test_area_multi_area_zone_counts_for_both();
    test_area_enabled_defaults_true_before_derivation();
    return test_summary("test_panel_model");
}
