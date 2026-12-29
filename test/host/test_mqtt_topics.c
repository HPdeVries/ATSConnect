/* mqtt_topics.c's device ID and topic string builders. */

#include <string.h>

#include "mqtt_topics.h"
#include "test_util.h"

static void test_format_device_id(void)
{
    uint8_t mac[6] = { 0x24, 0x6F, 0x28, 0xA4, 0xC1, 0xF8 };
    char out[ATS_MQTT_DEVICE_ID_LEN];
    ats_mqtt_format_device_id(mac, out, sizeof(out));
    EXPECT(strcmp(out, "atsc-a4c1f8") == 0); /* last 3 bytes, the design's own example */
}

static void test_topic_join(void)
{
    char out[64];
    size_t n = ats_mqtt_topic_join("atsc", "atsc-a4c1f8", "availability", out, sizeof(out));
    EXPECT(strcmp(out, "atsc/atsc-a4c1f8/availability") == 0);
    EXPECT_EQ_U(n, strlen(out));
}

static void test_topic_zone(void)
{
    char out[64];
    ats_mqtt_topic_zone("atsc", "atsc-a4c1f8", 13, "state", out, sizeof(out));
    EXPECT(strcmp(out, "atsc/atsc-a4c1f8/zone/13/state") == 0);

    ats_mqtt_topic_zone("atsc", "atsc-a4c1f8", 1, "attributes", out, sizeof(out));
    EXPECT(strcmp(out, "atsc/atsc-a4c1f8/zone/1/attributes") == 0);
}

static void test_topic_zone_bypass(void)
{
    /* zone/<n>/bypass/set and zone/<n>/bypass/state --
     * a dedicated builder so both spellings live in one place, not hand-typed
     * at every call site. */
    char out[64];
    ats_mqtt_topic_zone_bypass("atsc", "atsc-a4c1f8", 13, "set", out, sizeof(out));
    EXPECT(strcmp(out, "atsc/atsc-a4c1f8/zone/13/bypass/set") == 0);

    ats_mqtt_topic_zone_bypass("atsc", "atsc-a4c1f8", 13, "state", out, sizeof(out));
    EXPECT(strcmp(out, "atsc/atsc-a4c1f8/zone/13/bypass/state") == 0);
}

static void test_topic_area(void)
{
    char out[64];
    ats_mqtt_topic_area("atsc", "atsc-a4c1f8", 2, "state", out, sizeof(out));
    EXPECT(strcmp(out, "atsc/atsc-a4c1f8/area/2/state") == 0);
}

static void test_topic_custom_base(void)
{
    /* mqtt_base is independently configurable -- the device ID does NOT
     * follow it (the ID is always "atsc-..."). */
    char out[64];
    ats_mqtt_topic_join("myhouse", "atsc-a4c1f8", "event", out, sizeof(out));
    EXPECT(strcmp(out, "myhouse/atsc-a4c1f8/event") == 0);
}

static void test_topic_ha_config(void)
{
    char out[96];
    ats_mqtt_topic_ha_config("homeassistant", "binary_sensor", "atsc-a4c1f8", "zone_1", out, sizeof(out));
    EXPECT(strcmp(out, "homeassistant/binary_sensor/atsc-a4c1f8/zone_1/config") == 0);
}

static void test_topic_truncation_is_safe(void)
{
    char out[10];
    size_t n = ats_mqtt_topic_join("atsc", "atsc-a4c1f8", "availability", out, sizeof(out));
    EXPECT_EQ_U(n, sizeof(out) - 1); /* clamped, still NUL-terminated */
    EXPECT_EQ_U(strlen(out), sizeof(out) - 1);
}

/* "Panel status" plan, 2026-08-28 -- fault/<family>/<subject>/<leaf>. */
static void test_topic_fault(void)
{
    char out[64];
    ats_mqtt_topic_fault("atsc", "atsc-a4c1f8", "dgp_tamper", 1, "state", out, sizeof(out));
    EXPECT(strcmp(out, "atsc/atsc-a4c1f8/fault/dgp_tamper/1/state") == 0);

    ats_mqtt_topic_fault("atsc", "atsc-a4c1f8", "ras_tamper", 16, "state", out, sizeof(out));
    EXPECT(strcmp(out, "atsc/atsc-a4c1f8/fault/ras_tamper/16/state") == 0);
}

int main(void)
{
    test_format_device_id();
    test_topic_join();
    test_topic_zone();
    test_topic_zone_bypass();
    test_topic_area();
    test_topic_custom_base();
    test_topic_ha_config();
    test_topic_truncation_is_safe();
    test_topic_fault();
    return test_summary("test_mqtt_topics");
}
