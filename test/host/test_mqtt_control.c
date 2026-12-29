/* mqtt_control.c's topic/payload parsing, in isolation
 * from both the MQTT transport and panel_control -- pure string logic. */

#include <string.h>

#include "mqtt_control.h"
#include "test_util.h"

#define TLEN(s) (s), (sizeof(s) - 1)

static void test_area_set_arm(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/area/3/set"),
                                      TLEN("armed_away"), &msg);
    EXPECT(ok);
    EXPECT_EQ_U(msg.kind, ATS_MQTT_CONTROL_AREA_SET);
    EXPECT_EQ_U(msg.number, 3);
    EXPECT(msg.value);
}

static void test_area_set_disarm(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/area/16/set"),
                                      TLEN("disarmed"), &msg);
    EXPECT(ok);
    EXPECT_EQ_U(msg.kind, ATS_MQTT_CONTROL_AREA_SET);
    EXPECT_EQ_U(msg.number, 16);
    EXPECT(!msg.value);
}

static void test_zone_bypass_on(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/zone/34/bypass/set"),
                                      TLEN("ON"), &msg);
    EXPECT(ok);
    EXPECT_EQ_U(msg.kind, ATS_MQTT_CONTROL_ZONE_BYPASS);
    EXPECT_EQ_U(msg.number, 34);
    EXPECT(msg.value);
}

static void test_zone_bypass_off(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/zone/1/bypass/set"),
                                      TLEN("OFF"), &msg);
    EXPECT(ok);
    EXPECT_EQ_U(msg.kind, ATS_MQTT_CONTROL_ZONE_BYPASS);
    EXPECT_EQ_U(msg.number, 1);
    EXPECT(!msg.value);
}

static void test_output_set_on(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/output/3/set"),
                                      TLEN("ON"), &msg);
    EXPECT(ok);
    EXPECT_EQ_U(msg.kind, ATS_MQTT_CONTROL_OUTPUT_SET);
    EXPECT_EQ_U(msg.number, 3);
    EXPECT(msg.value);
}

static void test_output_set_off(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/output/16/set"),
                                      TLEN("OFF"), &msg);
    EXPECT(ok);
    EXPECT_EQ_U(msg.kind, ATS_MQTT_CONTROL_OUTPUT_SET);
    EXPECT_EQ_U(msg.number, 16);
    EXPECT(!msg.value);
}

static void test_custom_base_topic(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("myalarm", "atsc-a1b2c3", TLEN("myalarm/atsc-a1b2c3/area/2/set"),
                                      TLEN("armed_away"), &msg);
    EXPECT(ok);
    EXPECT_EQ_U(msg.number, 2);
}

static void test_wrong_device_id_rejected(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-ffffff/area/2/set"),
                                      TLEN("armed_away"), &msg);
    EXPECT(!ok);
}

static void test_unrecognized_payload_rejected(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/area/2/set"),
                                      TLEN("ARM_AWAY"), &msg); /* HA's own default, not our vocabulary */
    EXPECT(!ok);
}

static void test_non_numeric_number_rejected(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/area/x/set"),
                                      TLEN("armed_away"), &msg);
    EXPECT(!ok);
}

static void test_trailing_garbage_rejected(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/area/2/set/extra"),
                                      TLEN("armed_away"), &msg);
    EXPECT(!ok);
}

static void test_unrelated_topic_rejected(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/zone/1/state"),
                                      TLEN("open"), &msg);
    EXPECT(!ok);
}

static void test_overflowing_number_rejected(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/area/999999/set"),
                                      TLEN("armed_away"), &msg);
    EXPECT(!ok);
}

/* the `:<code>` suffix. */

static void test_area_set_with_code(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/area/1/set"),
                                      TLEN("disarmed:1234"), &msg);
    EXPECT(ok);
    EXPECT_EQ_U(msg.kind, ATS_MQTT_CONTROL_AREA_SET);
    EXPECT(!msg.value);
    EXPECT(msg.has_code);
    EXPECT(strcmp(msg.code, "1234") == 0);
}

static void test_zone_bypass_with_code(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/zone/5/bypass/set"),
                                      TLEN("ON:5678"), &msg);
    EXPECT(ok);
    EXPECT(msg.has_code);
    EXPECT(strcmp(msg.code, "5678") == 0);
}

static void test_no_code_leaves_has_code_false(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/area/1/set"),
                                      TLEN("armed_away"), &msg);
    EXPECT(ok);
    EXPECT(!msg.has_code);
    EXPECT(strcmp(msg.code, "") == 0);
}

static void test_none_code_parses_as_a_literal_code(void)
{
    /* HA renders an absent code through Jinja as Python's `None` --
     * mqtt_control.c itself doesn't special-case it (control_auth.h's job)
 * , it's just another code string here. */
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/area/1/set"),
                                      TLEN("armed_away:None"), &msg);
    EXPECT(ok);
    EXPECT(msg.has_code);
    EXPECT(strcmp(msg.code, "None") == 0);
}

static void test_second_colon_rejected(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/area/1/set"),
                                      TLEN("disarmed:12:34"), &msg);
    EXPECT(!ok);
}

static void test_overlong_code_rejected(void)
{
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/area/1/set"),
                                      TLEN("disarmed:12345678901234567890"), &msg);
    EXPECT(!ok);
}

static void test_empty_code_after_colon_has_code_true(void)
{
    /* A trailing bare ':' -- has_code true with an empty string, not the
     * same as no ':' at all. control_auth.h treats an empty code the same
     * as absent either way, but the parser itself must not conflate the
     * two shapes. */
    ats_mqtt_control_msg_t msg;
    bool ok = ats_mqtt_control_parse("atsc", "atsc-a1b2c3", TLEN("atsc/atsc-a1b2c3/area/1/set"),
                                      TLEN("disarmed:"), &msg);
    EXPECT(ok);
    EXPECT(msg.has_code);
    EXPECT(strcmp(msg.code, "") == 0);
}

int main(void)
{
    test_area_set_arm();
    test_area_set_disarm();
    test_zone_bypass_on();
    test_zone_bypass_off();
    test_output_set_on();
    test_output_set_off();
    test_custom_base_topic();
    test_wrong_device_id_rejected();
    test_unrecognized_payload_rejected();
    test_non_numeric_number_rejected();
    test_trailing_garbage_rejected();
    test_unrelated_topic_rejected();
    test_overflowing_number_rejected();
    test_area_set_with_code();
    test_zone_bypass_with_code();
    test_no_code_leaves_has_code_false();
    test_none_code_parses_as_a_literal_code();
    test_second_colon_rejected();
    test_overlong_code_rejected();
    test_empty_code_after_colon_has_code_true();
    return test_summary("test_mqtt_control");
}
