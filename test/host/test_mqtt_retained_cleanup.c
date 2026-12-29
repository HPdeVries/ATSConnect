/* Host tests for mqtt_retained_cleanup.c -- the diff logic,
 * including the zero-count guard the whole module exists for: a too-fast
 * panel reconnect returning a partial table read (the project's own "7 zones
 * with 0 areas is a real observed result") must never be read as "every
 * area is gone", or a naive diff would wipe every area entity a customer
 * has. */

#include "mqtt_retained_cleanup.h"

#include <string.h>

#include "test_util.h"

static void test_mark_and_diff_finds_removed_zone(void)
{
    ats_cleanup_set_t old_set, new_set;
    ats_cleanup_set_clear(&old_set);
    ats_cleanup_set_clear(&new_set);

    /* Last discovery published zones 1, 5, 12. */
    ats_cleanup_set_mark_zone(&old_set, 1);
    ats_cleanup_set_mark_zone(&old_set, 5);
    ats_cleanup_set_mark_zone(&old_set, 12);

    /* This discovery only has zones 1 and 12 -- zone 5 was reprogrammed away. */
    ats_cleanup_set_mark_zone(&new_set, 1);
    ats_cleanup_set_mark_zone(&new_set, 12);

    ats_cleanup_stale_t stale;
    const char         *skip_reason = NULL;
    bool ran = ats_cleanup_diff(&old_set, &new_set, /*zone_count=*/2, /*area_count=*/1, &stale, &skip_reason);
    EXPECT(ran);
    EXPECT(skip_reason == NULL);
    EXPECT_EQ_U(stale.zone_count, 1);
    EXPECT_EQ_U(stale.zone_numbers[0], 5);
    EXPECT_EQ_U(stale.area_count, 0);
}

static void test_diff_finds_removed_area(void)
{
    ats_cleanup_set_t old_set, new_set;
    ats_cleanup_set_clear(&old_set);
    ats_cleanup_set_clear(&new_set);

    ats_cleanup_set_mark_area(&old_set, 1);
    ats_cleanup_set_mark_area(&old_set, 2);
    ats_cleanup_set_mark_area(&old_set, 16); /* highest representable */
    ats_cleanup_set_mark_zone(&old_set, 1);
    ats_cleanup_set_mark_zone(&new_set, 1);
    ats_cleanup_set_mark_area(&new_set, 1);
    ats_cleanup_set_mark_area(&new_set, 16);

    ats_cleanup_stale_t stale;
    bool ran = ats_cleanup_diff(&old_set, &new_set, /*zone_count=*/1, /*area_count=*/2, &stale, NULL);
    EXPECT(ran);
    EXPECT_EQ_U(stale.zone_count, 0);
    EXPECT_EQ_U(stale.area_count, 1);
    EXPECT_EQ_U(stale.area_numbers[0], 2);
}

static void test_nothing_changed_is_not_stale(void)
{
    ats_cleanup_set_t old_set, new_set;
    ats_cleanup_set_clear(&old_set);
    ats_cleanup_set_clear(&new_set);
    ats_cleanup_set_mark_zone(&old_set, 7);
    ats_cleanup_set_mark_zone(&new_set, 7);
    ats_cleanup_set_mark_area(&old_set, 1);
    ats_cleanup_set_mark_area(&new_set, 1);

    ats_cleanup_stale_t stale;
    bool ran = ats_cleanup_diff(&old_set, &new_set, 1, 1, &stale, NULL);
    EXPECT(ran);
    EXPECT_EQ_U(stale.zone_count, 0);
    EXPECT_EQ_U(stale.area_count, 0);
}

/* The dangerous case this whole module exists to prevent: a partial
 * reconnect read reports zone_count > 0 but area_count == 0 even though the
 * old set has areas published. A naive diff (old-minus-new with no guard)
 * would treat every previously-published area as stale and delete it --
 * confirmed here as the failure this function must NOT exhibit. */
static void test_zero_area_count_skips_and_wipes_nothing(void)
{
    ats_cleanup_set_t old_set, new_set;
    ats_cleanup_set_clear(&old_set);
    ats_cleanup_set_clear(&new_set);
    ats_cleanup_set_mark_zone(&old_set, 1);
    ats_cleanup_set_mark_zone(&old_set, 2);
    ats_cleanup_set_mark_area(&old_set, 1);
    ats_cleanup_set_mark_area(&old_set, 2);
    ats_cleanup_set_mark_area(&old_set, 3);

    /* A partial read: 7 zones came back fine (mirrored here as 2 for
     * brevity), but the area table read nothing -- new_set's area bits are
     * all zero, exactly what the project's own constraint warns about. */
    ats_cleanup_set_mark_zone(&new_set, 1);
    ats_cleanup_set_mark_zone(&new_set, 2);

    ats_cleanup_stale_t stale;
    memset(&stale, 0xAA, sizeof(stale)); /* poison -- ats_cleanup_diff() must still zero it on the guard path */
    const char *skip_reason = NULL;
    bool ran = ats_cleanup_diff(&old_set, &new_set, /*zone_count=*/2, /*area_count=*/0, &stale, &skip_reason);

    EXPECT(!ran);
    EXPECT(skip_reason != NULL);
    EXPECT_EQ_U(stale.zone_count, 0);
    EXPECT_EQ_U(stale.area_count, 0);
}

/* Same guard, the other way round: zone_count == 0 must ALSO skip the whole
 * cleanup, including the area half -- the guard is "skip everything if
 * EITHER is zero", not "skip only the zero-count table". */
static void test_zero_zone_count_skips_area_cleanup_too(void)
{
    ats_cleanup_set_t old_set, new_set;
    ats_cleanup_set_clear(&old_set);
    ats_cleanup_set_clear(&new_set);
    ats_cleanup_set_mark_zone(&old_set, 1);
    ats_cleanup_set_mark_area(&old_set, 1);
    ats_cleanup_set_mark_area(&new_set, 1); /* areas read back fine and unchanged */

    ats_cleanup_stale_t stale;
    const char *skip_reason = NULL;
    bool ran = ats_cleanup_diff(&old_set, &new_set, /*zone_count=*/0, /*area_count=*/1, &stale, &skip_reason);

    EXPECT(!ran);
    EXPECT(skip_reason != NULL);
    EXPECT_EQ_U(stale.zone_count, 0);
    EXPECT_EQ_U(stale.area_count, 0); /* area 1's removal (if any) is NOT reported -- the whole pass was skipped */
}

static void test_mark_out_of_range_is_ignored(void)
{
    ats_cleanup_set_t set;
    ats_cleanup_set_clear(&set);
    ats_cleanup_set_mark_zone(&set, 0);
    ats_cleanup_set_mark_zone(&set, 129); /* ATS_MODEL_MAX_ZONES is 128 */
    ats_cleanup_set_mark_area(&set, 0);
    ats_cleanup_set_mark_area(&set, 17); /* ATS_MODEL_MAX_AREAS is 16 */
    ats_cleanup_set_mark_output(&set, 0);
    ats_cleanup_set_mark_output(&set, 33); /* ATS_MODEL_MAX_OUTPUTS is 32 */

    ats_cleanup_set_t empty;
    ats_cleanup_set_clear(&empty);
    EXPECT(memcmp(&set, &empty, sizeof(set)) == 0);
}

/* 2026-09-03: outputs are config-driven (app_config.h's output_list), never
 * panel-discovered, so removing one from the list and rebooting is not a
 * "partial table read" -- ats_cleanup_diff() must find it stale like any
 * other removed zone/area, under the same non-guarded conditions. */
static void test_diff_finds_removed_output(void)
{
    ats_cleanup_set_t old_set, new_set;
    ats_cleanup_set_clear(&old_set);
    ats_cleanup_set_clear(&new_set);

    /* Last discovery had outputs 1, 2, 17, 32 configured. */
    ats_cleanup_set_mark_output(&old_set, 1);
    ats_cleanup_set_mark_output(&old_set, 2);
    ats_cleanup_set_mark_output(&old_set, 17);
    ats_cleanup_set_mark_output(&old_set, 32);

    /* Operator removed output 2 from the list and rebooted. */
    ats_cleanup_set_mark_output(&new_set, 1);
    ats_cleanup_set_mark_output(&new_set, 17);
    ats_cleanup_set_mark_output(&new_set, 32);

    ats_cleanup_stale_t stale;
    bool ran = ats_cleanup_diff(&old_set, &new_set, /*zone_count=*/1, /*area_count=*/1, &stale, NULL);
    EXPECT(ran);
    EXPECT_EQ_U(stale.output_count, 1);
    EXPECT_EQ_U(stale.output_numbers[0], 2);
}

/* The behaviour save_published_set()/render_and_cleanup_retained() in
 * mqtt_publisher.c depend on: output staleness must be reported even when
 * the zone/area guard trips (ran == false), because outputs are never
 * subject to that guard -- see this function's own header comment in
 * mqtt_retained_cleanup.h. Without this, removing an output during exactly
 * the reconnect that also hits a partial zone/area read would silently lose
 * that output's cleanup for this pass with no way to recover it (unlike
 * zone/area, which self-corrects on the next complete discovery). */
static void test_output_diff_runs_even_when_zone_area_guard_trips(void)
{
    ats_cleanup_set_t old_set, new_set;
    ats_cleanup_set_clear(&old_set);
    ats_cleanup_set_clear(&new_set);
    ats_cleanup_set_mark_zone(&old_set, 1);
    ats_cleanup_set_mark_area(&old_set, 1);
    ats_cleanup_set_mark_output(&old_set, 5);
    /* area_count == 0 below trips the guard -- looks like a partial read. */
    ats_cleanup_set_mark_zone(&new_set, 1);
    /* Output 5 genuinely removed from the configured list this boot. */

    ats_cleanup_stale_t stale;
    const char *skip_reason = NULL;
    bool ran = ats_cleanup_diff(&old_set, &new_set, /*zone_count=*/1, /*area_count=*/0, &stale, &skip_reason);

    EXPECT(!ran); /* zone/area half correctly refused */
    EXPECT(skip_reason != NULL);
    EXPECT_EQ_U(stale.zone_count, 0); /* zone/area cleanup did NOT run */
    EXPECT_EQ_U(stale.area_count, 0);
    EXPECT_EQ_U(stale.output_count, 1); /* but output cleanup DID */
    EXPECT_EQ_U(stale.output_numbers[0], 5);
}

static void test_word_boundary_zone_numbers(void)
{
    ats_cleanup_set_t old_set, new_set;
    ats_cleanup_set_clear(&old_set);
    ats_cleanup_set_clear(&new_set);
    /* 32/33 cross a uint32_t word boundary in the bitmap; 128 is the
     * highest representable zone number. */
    ats_cleanup_set_mark_zone(&old_set, 32);
    ats_cleanup_set_mark_zone(&old_set, 33);
    ats_cleanup_set_mark_zone(&old_set, 128);
    /* new_set has none of them -- all three should show up as stale. */

    ats_cleanup_stale_t stale;
    bool ran = ats_cleanup_diff(&old_set, &new_set, 1, 1, &stale, NULL);
    EXPECT(ran);
    EXPECT_EQ_U(stale.zone_count, 3);
    EXPECT_EQ_U(stale.zone_numbers[0], 32);
    EXPECT_EQ_U(stale.zone_numbers[1], 33);
    EXPECT_EQ_U(stale.zone_numbers[2], 128);
}

int main(void)
{
    test_mark_and_diff_finds_removed_zone();
    test_diff_finds_removed_area();
    test_nothing_changed_is_not_stale();
    test_zero_area_count_skips_and_wipes_nothing();
    test_zero_zone_count_skips_area_cleanup_too();
    test_mark_out_of_range_is_ignored();
    test_word_boundary_zone_numbers();
    test_diff_finds_removed_output();
    test_output_diff_runs_even_when_zone_area_guard_trips();

    return test_summary("test_mqtt_retained_cleanup");
}
