/* Host tests for mqtt_publisher.c's portable half -- the coalescing intent
 * set and the message ring. The lock/signal macros
 * compile to nothing off-target (mqtt_publisher.c's own top comment, same
 * pattern as web/log_buffer.c), so this exercises the real bit-set/ring
 * logic, not a stub. Everything ESP-IDF-only (the task, the model/session/
 * config reads, the actual ats_mqtt_publish() calls) is unreachable here by
 * design -- nothing to stub, nothing to test on the host. */

#include "mqtt_publisher.h"

#include <string.h>

#include "test_util.h"

static void test_messages_before_intents(void)
{
    ats_mqtt_publisher_reset();

    /* Mark a zone AND an area FIRST, then enqueue a message -- if the
     * priority were "first in, first out" the zone would win. It must not:
     * every pending message drains before a single intent is looked at. */
    ats_mqtt_publisher_mark_zone(5);
    ats_mqtt_publisher_mark_area(2);
    ats_mqtt_publisher_enqueue_message("event", "{\"name\":\"zone_in_alarm\"}", false);

    ats_mqtt_publisher_work_t w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_MESSAGE);
    EXPECT(strcmp(w.message.topic_suffix, "event") == 0);
    EXPECT(strcmp(w.message.payload, "{\"name\":\"zone_in_alarm\"}") == 0);
    EXPECT(w.message.retain == false);

    /* Message drained -- now the intents surface, zone before area (this
     * module's own tie-break, not a spec requirement). */
    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_ZONE);
    EXPECT_EQ_U(w.zone_number, 5);

    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_AREA);
    EXPECT_EQ_U(w.area_number, 2);

    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_NONE);
}

static void test_two_marks_one_render(void)
{
    ats_mqtt_publisher_reset();

    ats_mqtt_publisher_mark_zone(7);
    ats_mqtt_publisher_mark_zone(7); /* second mark on the same zone before any drain -- must collapse */

    ats_mqtt_publisher_work_t w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_ZONE);
    EXPECT_EQ_U(w.zone_number, 7);

    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_NONE); /* not a second ZONE 7 */

    /* Same coalescing for an area and for a flag. */
    ats_mqtt_publisher_mark_area(3);
    ats_mqtt_publisher_mark_area(3);
    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_AREA);
    EXPECT_EQ_U(w.area_number, 3);
    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_NONE);

    ats_mqtt_publisher_mark_flag(ATS_MQTT_PUB_FLAG_PANEL_INFO);
    ats_mqtt_publisher_mark_flag(ATS_MQTT_PUB_FLAG_PANEL_INFO);
    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_FLAG);
    EXPECT(w.flag == ATS_MQTT_PUB_FLAG_PANEL_INFO);
    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_NONE);
}

static void test_full_state_clears_pending_zone_area_marks(void)
{
    ats_mqtt_publisher_reset();

    /* A zone/area were marked individually, then a full-state republish
     * comes along (e.g. a reconnect) -- full_state's own render already
     * covers every zone/area, so the leftover individual marks must not
     * produce a redundant second publish of the same, still-current data. */
    ats_mqtt_publisher_mark_zone(1);
    ats_mqtt_publisher_mark_area(1);
    ats_mqtt_publisher_mark_flag(ATS_MQTT_PUB_FLAG_FULL_STATE);

    ats_mqtt_publisher_work_t w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_FLAG);
    EXPECT(w.flag == ATS_MQTT_PUB_FLAG_FULL_STATE);

    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_NONE); /* zone 1 / area 1 marks were dropped, not queued behind it */
}

static void test_zone_number_range_and_bit_index(void)
{
    ats_mqtt_publisher_reset();

    /* Lowest and highest representable zone numbers, and a mid-range one
     * that crosses a 32-bit word boundary (bit index 31/32). */
    ats_mqtt_publisher_mark_zone(1);
    ats_mqtt_publisher_mark_zone(128);
    ats_mqtt_publisher_mark_zone(32);
    ats_mqtt_publisher_mark_zone(33);
    ats_mqtt_publisher_mark_zone(0); /* not a representable zone number -- silently ignored, no flag either */

    ats_mqtt_publisher_work_t w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_ZONE);
    EXPECT_EQ_U(w.zone_number, 1);

    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_ZONE);
    EXPECT_EQ_U(w.zone_number, 32);

    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_ZONE);
    EXPECT_EQ_U(w.zone_number, 33);

    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_ZONE);
    EXPECT_EQ_U(w.zone_number, 128);

    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_NONE); /* zone 0 never became work, and marked no flag */

    ats_mqtt_publisher_mark_area(0);   /* out of range -- silently ignored */
    ats_mqtt_publisher_mark_area(17);  /* out of range -- silently ignored */
    ats_mqtt_publisher_mark_area(16);  /* highest representable area */
    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_AREA);
    EXPECT_EQ_U(w.area_number, 16);
    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_NONE);
}

static void test_mark_zone_above_ceiling_falls_back_to_full_state(void)
{
    ats_mqtt_publisher_reset();

    /* the alarm-latch design: a real installation numbers a zone
     * above ATS_MODEL_MAX_ZONES (the ATS4001 rig has zone 200)
 * . Silently dropping the mark meant that zone's state
     * changes never republished at all -- fail-safe instead: fall back to
     * a full-state republish, which does reach it, and mark no zone bit
     * (there is none to mark). */
    ats_mqtt_publisher_mark_zone(200);

    ats_mqtt_publisher_work_t w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_FLAG);
    EXPECT(w.flag == ATS_MQTT_PUB_FLAG_FULL_STATE);

    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_NONE);

    /* Zone 0 stays a true no-op -- it isn't a representable panel zone
     * number at all (1-based numbering), so unlike an out-of-range
     * positive number it must not fall back to anything either. */
    ats_mqtt_publisher_reset();
    ats_mqtt_publisher_mark_zone(0);
    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_NONE);

    /* 128 -- the top of the bitmap -- still marks the zone bit itself, not
     * the fallback. */
    ats_mqtt_publisher_reset();
    ats_mqtt_publisher_mark_zone(128);
    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_ZONE);
    EXPECT_EQ_U(w.zone_number, 128);
}

static void test_ring_overflow_drops_oldest(void)
{
    ats_mqtt_publisher_reset();
    EXPECT_EQ_U(ats_mqtt_publisher_message_overflow_count(), 0);

    char suffix[16];
    char payload[16];
    /* One more than the ring holds -- slot 1 ("msg0") must be the one lost. */
    for (int i = 0; i < ATS_MQTT_PUB_RING_SLOTS + 1; i++) {
        snprintf(suffix, sizeof(suffix), "s%d", i);
        snprintf(payload, sizeof(payload), "msg%d", i);
        ats_mqtt_publisher_enqueue_message(suffix, payload, false);
    }
    EXPECT_EQ_U(ats_mqtt_publisher_message_overflow_count(), 1);

    for (int i = 1; i <= ATS_MQTT_PUB_RING_SLOTS; i++) {
        ats_mqtt_publisher_work_t w = ats_mqtt_publisher_next_work();
        EXPECT(w.kind == ATS_MQTT_PUB_WORK_MESSAGE);
        char want[16];
        snprintf(want, sizeof(want), "msg%d", i); /* msg0 is gone -- msg1..msg8 survive */
        EXPECT(strcmp(w.message.payload, want) == 0);
    }
    ats_mqtt_publisher_work_t w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_NONE);
}

static void test_clock_skew_and_notify_failure_cache(void)
{
    ats_mqtt_publisher_reset();

    int32_t seconds = -1;
    EXPECT(ats_mqtt_publisher_get_clock_skew(&seconds) == false); /* never synced yet */

    ats_mqtt_publisher_set_clock_skew(true, 42);
    EXPECT(ats_mqtt_publisher_get_clock_skew(&seconds) == true);
    EXPECT_EQ_U((unsigned long)seconds, 42);
    ats_mqtt_publisher_work_t w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_FLAG);
    EXPECT(w.flag == ATS_MQTT_PUB_FLAG_CLOCK_SKEW);

    ats_mqtt_publisher_set_notify_failure(3, "HTTP 500 after 3 attempt(s)");
    uint32_t count = 0;
    char last_error[96];
    ats_mqtt_publisher_get_notify_failure(&count, last_error, sizeof(last_error));
    EXPECT_EQ_U(count, 3);
    EXPECT(strcmp(last_error, "HTTP 500 after 3 attempt(s)") == 0);
    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_FLAG);
    EXPECT(w.flag == ATS_MQTT_PUB_FLAG_NOTIFY_FAILURES);
}

/* messages (event/alarm/control-result/...) must get a
 * different QoS than intents (zone/area/flag renders, including
 * CLEANUP_RETAINED's own deletes) -- the whole point of
 * ats_mqtt_publisher_qos_for_kind() being a pure, portable function rather
 * than a literal typed at each ESP-IDF-only call site. */
static void test_qos_differs_by_kind(void)
{
    EXPECT(ats_mqtt_publisher_qos_for_kind(ATS_MQTT_PUB_WORK_MESSAGE) == ATS_MQTT_QOS_MESSAGE);
    EXPECT(ats_mqtt_publisher_qos_for_kind(ATS_MQTT_PUB_WORK_ZONE) == ATS_MQTT_QOS_INTENT);
    EXPECT(ats_mqtt_publisher_qos_for_kind(ATS_MQTT_PUB_WORK_AREA) == ATS_MQTT_QOS_INTENT);
    EXPECT(ats_mqtt_publisher_qos_for_kind(ATS_MQTT_PUB_WORK_FLAG) == ATS_MQTT_QOS_INTENT);
    EXPECT(ats_mqtt_publisher_qos_for_kind(ATS_MQTT_PUB_WORK_FAULT) == ATS_MQTT_QOS_INTENT);
    EXPECT(ats_mqtt_publisher_qos_for_kind(ATS_MQTT_PUB_WORK_NONE) == ATS_MQTT_QOS_INTENT);
    EXPECT(ats_mqtt_publisher_qos_for_kind(ATS_MQTT_PUB_WORK_MESSAGE) != ats_mqtt_publisher_qos_for_kind(ATS_MQTT_PUB_WORK_ZONE));
}

/* "Panel status" plan, 2026-08-28 -- ats_mqtt_publisher_mark_fault()'s own
 * coalescing set, same shape as the zone/area bitmaps above: two marks on
 * the same index collapse, a fault mark drains after zone/area (this
 * module's own tie-break, not a spec requirement), out-of-range is
 * silently ignored, and FULL_STATE drops any pending fault marks too
 * (its own render already covers every known fault). */
static void test_fault_mark_coalesces_and_drains_last(void)
{
    ats_mqtt_publisher_reset();

    ats_mqtt_publisher_mark_area(1);
    ats_mqtt_publisher_mark_fault(3);
    ats_mqtt_publisher_mark_fault(3); /* collapses */

    ats_mqtt_publisher_work_t w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_AREA); /* area still drains before fault */

    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_FAULT);
    EXPECT_EQ_U(w.fault_index, 3);

    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_NONE); /* not a second FAULT 3 */

    ats_mqtt_publisher_mark_fault(0);
    ats_mqtt_publisher_mark_fault(ATS_MODEL_MAX_FAULTS - 1);
    ats_mqtt_publisher_mark_fault(ATS_MODEL_MAX_FAULTS); /* out of range -- silently ignored */

    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_FAULT);
    EXPECT_EQ_U(w.fault_index, 0);
    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_FAULT);
    EXPECT_EQ_U(w.fault_index, ATS_MODEL_MAX_FAULTS - 1);
    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_NONE);
}

static void test_full_state_clears_pending_fault_marks(void)
{
    ats_mqtt_publisher_reset();

    ats_mqtt_publisher_mark_fault(5);
    ats_mqtt_publisher_mark_flag(ATS_MQTT_PUB_FLAG_FULL_STATE);

    ats_mqtt_publisher_work_t w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_FLAG);
    EXPECT(w.flag == ATS_MQTT_PUB_FLAG_FULL_STATE);

    w = ats_mqtt_publisher_next_work();
    EXPECT(w.kind == ATS_MQTT_PUB_WORK_NONE); /* fault 5's mark was dropped, not queued behind it */
}

int main(void)
{
    test_messages_before_intents();
    test_two_marks_one_render();
    test_full_state_clears_pending_zone_area_marks();
    test_zone_number_range_and_bit_index();
    test_mark_zone_above_ceiling_falls_back_to_full_state();
    test_ring_overflow_drops_oldest();
    test_clock_skew_and_notify_failure_cache();
    test_qos_differs_by_kind();
    test_fault_mark_coalesces_and_drains_last();
    test_full_state_clears_pending_fault_marks();

    return test_summary("test_mqtt_publisher");
}
