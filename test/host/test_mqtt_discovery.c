/* mqtt_discovery.c's zone type->device_class table and
 * HA discovery config payload construction. */

#include <string.h>

#include "mqtt_discovery.h"
#include "test_util.h"

static void test_zone_device_class(void)
{
    EXPECT(strcmp(ats_mqtt_zone_device_class(0x43), "smoke") == 0);  /* Branddetector */
    EXPECT(strcmp(ats_mqtt_zone_device_class(0x0D), "door") == 0);
    EXPECT(strcmp(ats_mqtt_zone_device_class(0x0E), "door") == 0);
    EXPECT(strcmp(ats_mqtt_zone_device_class(0x02), "motion") == 0);
    EXPECT(strcmp(ats_mqtt_zone_device_class(0x03), "motion") == 0);
    /* Unknown types must never break anything -- generic opening.
 * */
    EXPECT(strcmp(ats_mqtt_zone_device_class(0x99), "opening") == 0);
    EXPECT(strcmp(ats_mqtt_zone_device_class(0x00), "opening") == 0);
}

static ats_mqtt_discovery_ctx_t make_ctx(void)
{
    ats_mqtt_discovery_ctx_t ctx;
    strcpy(ctx.device_id, "atsc-a4c1f8");
    ctx.mqtt_base = "atsc";
    ctx.discovery_prefix = "homeassistant";
    ctx.dev_name = "ATS Connect";
    ctx.sw_version = "3001.0407.10";
    ctx.control_enabled = false; /* explicit -- ctx is otherwise field-by-field assigned, uninitialized would be UB */
    ctx.pin_set = false;
    ctx.pin_arm = false;
    ctx.control_output_enabled = false;
    return ctx;
}

static void test_zone_discovery_payload(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    ats_model_zone_t z;
    memset(&z, 0, sizeof(z));
    z.number = 1;
    strcpy(z.name, "Hall Closet");
    z.type = 0x0D;

    char out[640];
    size_t n = ats_mqtt_discovery_zone_payload(&ctx, &z, out, sizeof(out));
    EXPECT(n > 0);
    /* Must FIT, not merely render: a truncated discovery payload is invalid
     * JSON and Home Assistant silently drops the entity. */
    EXPECT(n < sizeof(out) - 1);
    EXPECT(strstr(out, "\"name\":\"Hall Closet\"") != NULL);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_zone_1\"") != NULL);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/zone/1/state\"") != NULL);
    EXPECT(strstr(out, "\"payload_on\":\"open\"") != NULL);
    EXPECT(strstr(out, "\"payload_off\":\"closed\"") != NULL);
    EXPECT(strstr(out, "\"device_class\":\"door\"") != NULL);
    EXPECT(strstr(out, "\"json_attributes_topic\":\"atsc/atsc-a4c1f8/zone/1/attributes\"") != NULL);
    /* the open/closed sensor depends on TWO availability topics -- the
     * device-wide one and its own staleness one -- so it takes HA's list form.
     * `availability_mode: all` is not decoration: the default (`latest`) lets
     * whichever topic published most recently win, so "the bridge is online"
     * would keep overriding "this zone's value has expired". */
    EXPECT(strstr(out, "\"availability_mode\":\"all\"") != NULL);
    EXPECT(strstr(out, "\"topic\":\"atsc/atsc-a4c1f8/availability\"") != NULL);
    EXPECT(strstr(out, "\"topic\":\"atsc/atsc-a4c1f8/zone/1/availability\"") != NULL);
    EXPECT(strstr(out, "\"availability_topic\"") == NULL); /* the single-topic form must be gone */
    EXPECT(strstr(out, "\"identifiers\":[\"atsc-a4c1f8\"]") != NULL);
    EXPECT(strstr(out, "\"sw_version\":\"3001.0407.10\"") != NULL);
}

static void test_area_discovery_payload(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    ats_model_area_t a;
    memset(&a, 0, sizeof(a));
    a.number = 2;
    strcpy(a.name, "Verdieping");

    char out[640];
    size_t n = ats_mqtt_discovery_area_payload(&ctx, &a, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_area_2\"") != NULL);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/area/2/state\"") != NULL);
    EXPECT(strstr(out, "\"payload_on\":\"armed_away\"") != NULL);
    EXPECT(strstr(out, "\"payload_off\":\"disarmed\"") != NULL);
    /* control_enabled=false -- plain binary_sensor, no command_topic at
     * all (a control-capable entity would advertise a
     * capability this config doesn't have). */
    EXPECT(strstr(out, "\"command_topic\"") == NULL);
    EXPECT(strstr(out, "\"payload_arm_away\"") == NULL);
    /* supported_features is an alarm_control_panel-only field -- a plain
     * binary_sensor has no arm-mode concept at all to restrict. */
    EXPECT(strstr(out, "\"supported_features\"") == NULL);
}

static void test_area_component_helper(void)
{
    /* the single source of truth for the area
     * component string -- both the topic (main.c) and the payload shape
     * (this module's own ats_mqtt_discovery_area_payload()) must derive
     * from this, never an independent conditional. */
    EXPECT(strcmp(ats_mqtt_discovery_area_component(true), "alarm_control_panel") == 0);
    EXPECT(strcmp(ats_mqtt_discovery_area_component(false), "binary_sensor") == 0);
    /* The "alternative to delete" use: passing the negation must
     * always yield the OTHER of the two known values. */
    EXPECT(strcmp(ats_mqtt_discovery_area_component(!true), "binary_sensor") == 0);
    EXPECT(strcmp(ats_mqtt_discovery_area_component(!false), "alarm_control_panel") == 0);
}

static void test_area_discovery_payload_alarm_control_panel_when_control_enabled(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    ctx.control_enabled = true;
    ats_model_area_t a;
    memset(&a, 0, sizeof(a));
    a.number = 2;
    strcpy(a.name, "Verdieping");

    /* 800, not 640 -- the alarm_control_panel branch (command_topic plus
     * four payload/state fields plus code_arm_required/code_disarm_required
     * plus supported_features) is 680 bytes; 640 has no headroom left for
     * this specific payload. The real device never has this problem --
     * main.c's shared discovery buffer is 1100 bytes -- this is purely a
     * host-test buffer that needs to keep pace. */
    char out[800];
    size_t n = ats_mqtt_discovery_area_payload(&ctx, &a, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_area_2\"") != NULL);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/area/2/state\"") != NULL);
    EXPECT(strstr(out, "\"command_topic\":\"atsc/atsc-a4c1f8/area/2/set\"") != NULL);
    /* Explicit vocabulary matching mqtt_control.c's parser exactly --
     * never left at HA's own ARM_AWAY/DISARM defaults. */
    EXPECT(strstr(out, "\"payload_arm_away\":\"armed_away\"") != NULL);
    EXPECT(strstr(out, "\"payload_disarm\":\"disarmed\"") != NULL);
    EXPECT(strstr(out, "\"state_armed_away\":\"armed_away\"") != NULL);
    EXPECT(strstr(out, "\"state_disarmed\":\"disarmed\"") != NULL);
    /* No per-action code field -- the protocol has none to honestly ask for. */
    EXPECT(strstr(out, "\"code\"") == NULL);
    /* Must be explicit false, not omitted -- HA's MQTT alarm_control_panel
     * defaults both to true, so leaving them out makes HA prompt for a code
     * with nothing configured to check it against (found live 2026-08-15). */
    EXPECT(strstr(out, "\"code_arm_required\":false") != NULL);
    EXPECT(strstr(out, "\"code_disarm_required\":false") != NULL);
    /* HA's MQTT alarm_control_panel defaults to all six arm modes (away,
     * home, night, vacation, custom bypass, trigger) when this field is
     * absent -- the panel only knows armed/disarmed, so advertise only
     * arm_away, the same dishonest-capability guard as code_arm_required
     * above (found live 2026-08-15, HA showed all six). */
    EXPECT(strstr(out, "\"supported_features\":[\"arm_away\"]") != NULL);
}

static void test_area_discovery_payload_pin_set(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    ctx.control_enabled = true;
    ctx.pin_set = true;
    ctx.pin_arm = false;
    ats_model_area_t a;
    memset(&a, 0, sizeof(a));
    a.number = 2;
    strcpy(a.name, "Verdieping");

    char out[800];
    size_t n = ats_mqtt_discovery_area_payload(&ctx, &a, out, sizeof(out));
    EXPECT(n > 0);
    /* REMOTE_CODE, never the literal PIN. */
    EXPECT(strstr(out, "\"code\":\"REMOTE_CODE\"") != NULL);
    EXPECT(strstr(out, "\"command_template\":\"{{ action }}:{{ code }}\"") != NULL);
    /* control_pin_arm=false -- arm ungated, disarm always gated once a PIN exists. */
    EXPECT(strstr(out, "\"code_arm_required\":false") != NULL);
    EXPECT(strstr(out, "\"code_disarm_required\":true") != NULL);
}

static void test_area_discovery_payload_pin_set_arm_required(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    ctx.control_enabled = true;
    ctx.pin_set = true;
    ctx.pin_arm = true;
    ats_model_area_t a;
    memset(&a, 0, sizeof(a));
    a.number = 1;
    strcpy(a.name, "Beneden");

    char out[800];
    size_t n = ats_mqtt_discovery_area_payload(&ctx, &a, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"code_arm_required\":true") != NULL);
    EXPECT(strstr(out, "\"code_disarm_required\":true") != NULL);
}

static void test_control_result_discovery_payload(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    ctx.control_enabled = true;

    char out[640];
    size_t n = ats_mqtt_discovery_control_result_payload(&ctx, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"name\":\"Control result\"") != NULL);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_control_result\"") != NULL);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/control/result\"") != NULL);
    EXPECT(strstr(out, "\"value_template\":\"{{ value_json.result }}\"") != NULL);
    EXPECT(strstr(out, "\"json_attributes_topic\":\"atsc/atsc-a4c1f8/control/result\"") != NULL);
    EXPECT(strstr(out, "\"entity_category\":\"diagnostic\"") != NULL);
}

static void test_zone_bypass_discovery_payload(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    ats_model_zone_t z;
    memset(&z, 0, sizeof(z));
    z.number = 3;
    strcpy(z.name, "Kitchen");

    char out[640];
    size_t n = ats_mqtt_discovery_zone_bypass_payload(&ctx, &z, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"name\":\"Kitchen Bypass\"") != NULL);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_zone_3_bypass\"") != NULL);
    EXPECT(strstr(out, "\"command_topic\":\"atsc/atsc-a4c1f8/zone/3/bypass/set\"") != NULL);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/zone/3/bypass/state\"") != NULL);
    EXPECT(strstr(out, "\"payload_on\":\"ON\"") != NULL);
    EXPECT(strstr(out, "\"payload_off\":\"OFF\"") != NULL);
    EXPECT(strstr(out, "\"identifiers\":[\"atsc-a4c1f8\"]") != NULL); /* same device as everything else */
}

static void test_output_discovery_payload(void)
{
    /* fixed range, no per-output model struct
     * (2026-09-01 decision), so this takes the output number directly. */
    ats_mqtt_discovery_ctx_t ctx = make_ctx();

    char out[640];
    size_t n = ats_mqtt_discovery_output_payload(&ctx, 3, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"name\":\"Output 3\"") != NULL);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_output_3\"") != NULL);
    EXPECT(strstr(out, "\"command_topic\":\"atsc/atsc-a4c1f8/output/3/set\"") != NULL);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/output/3/state\"") != NULL);
    EXPECT(strstr(out, "\"payload_on\":\"ON\"") != NULL);
    EXPECT(strstr(out, "\"payload_off\":\"OFF\"") != NULL);
    EXPECT(strstr(out, "\"identifiers\":[\"atsc-a4c1f8\"]") != NULL);
}

static void test_zone_alarm_discovery_payload(void)
{
    /* the alarm-latch design Stage 1 (D2) -- a second binary_sensor per
     * zone, distinct unique_id/name/state_topic from the zone's own
     * open/closed entity, no json_attributes_topic (the zone's own entity
     * already carries the attributes; a second copy here would only double
     * the retained payload). */
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    ats_model_zone_t z;
    memset(&z, 0, sizeof(z));
    z.number = 5;
    strcpy(z.name, "Attic Smoke");

    char out[640];
    size_t n = ats_mqtt_discovery_zone_alarm_payload(&ctx, &z, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"name\":\"Attic Smoke Alarm\"") != NULL);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_zone_5_alarm\"") != NULL);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/zone/5/alarm/state\"") != NULL);
    EXPECT(strstr(out, "\"payload_on\":\"ON\"") != NULL);
    EXPECT(strstr(out, "\"payload_off\":\"OFF\"") != NULL);
    EXPECT(strstr(out, "\"device_class\":\"safety\"") != NULL);
    EXPECT(strstr(out, "\"json_attributes_topic\"") == NULL); /* deliberately not duplicated here */
    EXPECT(strstr(out, "\"identifiers\":[\"atsc-a4c1f8\"]") != NULL); /* same device as everything else */
}

static void test_panel_state_discovery_payload(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    char out[640];
    size_t n = ats_mqtt_discovery_panel_state_payload(&ctx, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_panel_state\"") != NULL);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/panel/state\"") != NULL);
}

static void test_panel_version_discovery_payload(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    char out[640];
    size_t n = ats_mqtt_discovery_panel_version_payload(&ctx, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/panel/info\"") != NULL);
    EXPECT(strstr(out, "\"value_template\":\"{{ value_json.firmware }}\"") != NULL);
}

static void test_panel_clock_skew_discovery_payload(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    char out[640];
    size_t n = ats_mqtt_discovery_panel_clock_skew_payload(&ctx, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"name\":\"Panel clock skew\"") != NULL);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_panel_clock_skew\"") != NULL);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/panel/clock_skew\"") != NULL);
    EXPECT(strstr(out, "\"unit_of_measurement\":\"s\"") != NULL);
    EXPECT(strstr(out, "\"state_class\":\"measurement\"") != NULL);
    EXPECT(strstr(out, "\"entity_category\":\"diagnostic\"") != NULL);
}

/* "Panel status" plan, 2026-08-28. */
static void test_fault_discovery_payload(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    char out[640];
    size_t n = ats_mqtt_discovery_fault_payload(&ctx, ATS_FAULT_FAMILY_DGP_TAMPER, 1, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_fault_dgp_tamper_1\"") != NULL);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/fault/dgp_tamper/1/state\"") != NULL);
    EXPECT(strstr(out, "\"device_class\":\"tamper\"") != NULL);
    EXPECT(strstr(out, "\"entity_category\":\"diagnostic\"") != NULL);

    /* The dgp, hll and ras variants of "the same" fault must never collide
     * on unique_id or topic -- that would be the exact bug fault_vocab.h's
     * own top comment documents avoiding. */
    n = ats_mqtt_discovery_fault_payload(&ctx, ATS_FAULT_FAMILY_RAS_TAMPER, 1, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_fault_ras_tamper_1\"") != NULL);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/fault/ras_tamper/1/state\"") != NULL);

    n = ats_mqtt_discovery_fault_payload(&ctx, ATS_FAULT_FAMILY_RAS_OFFLINE, 2, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"device_class\":\"connectivity\"") != NULL);
}

static void test_supply_discovery_payloads(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    char out[640];

    size_t n = ats_mqtt_discovery_supply_voltage_payload(&ctx, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_panel_supply_voltage\"") != NULL);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/panel/supply\"") != NULL);
    EXPECT(strstr(out, "\"unit_of_measurement\":\"V\"") != NULL);
    EXPECT(strstr(out, "\"device_class\":\"voltage\"") != NULL);

    n = ats_mqtt_discovery_supply_current_payload(&ctx, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_panel_supply_current\"") != NULL);
    EXPECT(strstr(out, "\"unit_of_measurement\":\"mA\"") != NULL);
    EXPECT(strstr(out, "\"device_class\":\"current\"") != NULL);
    /* on_battery rides along as an attribute on this same topic, not a
     * separate entity. */
    EXPECT(strstr(out, "\"json_attributes_topic\":\"atsc/atsc-a4c1f8/panel/supply\"") != NULL);
}

/* "Run diagnosis" / "Sync panel clock" MQTT buttons -- always available,
 * never gated on control_enabled (mqtt_discovery.h's own doc comment). */
static void test_system_button_discovery_payloads(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    char out[640];

    size_t n = ats_mqtt_discovery_run_diagnosis_button_payload(&ctx, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_run_diagnosis\"") != NULL);
    EXPECT(strstr(out, "\"command_topic\":\"atsc/atsc-a4c1f8/system/run_diagnosis/set\"") != NULL);
    EXPECT(strstr(out, "\"payload_press\":\"PRESS\"") != NULL);
    EXPECT(strstr(out, "\"entity_category\":\"diagnostic\"") != NULL);

    n = ats_mqtt_discovery_sync_clock_button_payload(&ctx, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_sync_clock\"") != NULL);
    EXPECT(strstr(out, "\"command_topic\":\"atsc/atsc-a4c1f8/system/sync_clock/set\"") != NULL);
    EXPECT(strstr(out, "\"entity_category\":\"config\"") != NULL);
}

static void test_event_important_discovery_payload(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    /* 1400, not 640 -- the generated event_types array makes this the
     * biggest discovery payload the product builds. Measured 1167 bytes on
     * 2026-08-27; it was 1100 here and in mqtt_publisher.c, and curating five
     * more codes into event_vocab.c pushed it over both. This assertion is
     * what caught that, so keep the two numbers equal. */
    char out[1400];
    size_t n = ats_mqtt_discovery_event_important_payload(&ctx, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"name\":\"Important event\"") != NULL);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_event_important\"") != NULL);
    /* MUST be the non-retained topic -- an event entity on the
     * retained one replays on every HA restart. */
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/event/important\"") != NULL);
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/event/important/last\"") == NULL);
    /* Must render to a JSON object with a literal `event_type` key -- HA's
     * MQTT event platform re-parses the template's OUTPUT as JSON and
     * requires that exact key. A bare `{{ value_json.name }}` renders to
     * an unquoted string, not valid JSON -- found live 2026-08-15, entity
     * state stuck on "Onbekend"/Unknown despite real events arriving. */
    EXPECT(strstr(out, "\"value_template\":\"{{ {'event_type': value_json.name} | tojson }}\"") != NULL);
    EXPECT(strstr(out, "\"json_attributes_topic\":\"atsc/atsc-a4c1f8/event/important\"") != NULL);
    EXPECT(strstr(out, "\"entity_category\":\"diagnostic\"") != NULL);
    /* generated, not hand-written -- spot-check one name per
     * important class plus the two bypass names, and that a non-important
     * name (an alarm's own restore, still class "alarm", so it belongs
     * too) and a genuinely excluded one (trouble/access/system) land on
     * the right side. */
    EXPECT(strstr(out, "\"event_types\":[") != NULL);
    EXPECT(strstr(out, "\"zone_alarm\"") != NULL);
    EXPECT(strstr(out, "\"zone_alarm_restore\"") != NULL);
    EXPECT(strstr(out, "\"area_armed\"") != NULL);
    EXPECT(strstr(out, "\"area_disarmed\"") != NULL);
    EXPECT(strstr(out, "\"expander_tamper\"") != NULL);
    EXPECT(strstr(out, "\"zone_bypassed\"") != NULL);
    EXPECT(strstr(out, "\"zone_unbypassed\"") != NULL);
    EXPECT(strstr(out, "\"mains_fail\"") == NULL);       /* trouble, excluded */
    EXPECT(strstr(out, "\"code_entered\"") == NULL);     /* access, excluded */
    EXPECT(strstr(out, "\"panel_restart\"") == NULL);    /* system, excluded */
    EXPECT(strstr(out, "\"other\"") == NULL);             /* never important */
}

static void test_event_important_sensor_discovery_payload(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    char out[900]; /* the value_template's own Jinja expression makes this ~700 bytes */
    size_t n = ats_mqtt_discovery_event_important_sensor_payload(&ctx, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"name\":\"Last important event\"") != NULL);
    EXPECT(strstr(out, "\"unique_id\":\"atsc-a4c1f8_event_important_last\"") != NULL);
    /* the dashboard sensor is the one on the RETAINED topic. */
    EXPECT(strstr(out, "\"state_topic\":\"atsc/atsc-a4c1f8/event/important/last\"") != NULL);
    EXPECT(strstr(out, "\"entity_category\":\"diagnostic\"") != NULL);
    EXPECT(strstr(out, "value_json.ts") != NULL);
    EXPECT(strstr(out, "value_json.name") != NULL);
    EXPECT(strstr(out, "truncate(255") != NULL); /* HA's own sensor state length limit */
}

static void test_discovery_payload_escapes_name(void)
{
    ats_mqtt_discovery_ctx_t ctx = make_ctx();
    ats_model_zone_t z;
    memset(&z, 0, sizeof(z));
    z.number = 1;
    strcpy(z.name, "Say \"hi\"");

    char out[640];
    ats_mqtt_discovery_zone_payload(&ctx, &z, out, sizeof(out));
    EXPECT(strstr(out, "\"name\":\"Say \\\"hi\\\"\"") != NULL);
}

int main(void)
{
    test_zone_device_class();
    test_zone_discovery_payload();
    test_area_component_helper();
    test_area_discovery_payload();
    test_area_discovery_payload_alarm_control_panel_when_control_enabled();
    test_area_discovery_payload_pin_set();
    test_area_discovery_payload_pin_set_arm_required();
    test_control_result_discovery_payload();
    test_zone_bypass_discovery_payload();
    test_output_discovery_payload();
    test_zone_alarm_discovery_payload();
    test_panel_state_discovery_payload();
    test_panel_version_discovery_payload();
    test_panel_clock_skew_discovery_payload();
    test_fault_discovery_payload();
    test_supply_discovery_payloads();
    test_system_button_discovery_payloads();
    test_event_important_discovery_payload();
    test_event_important_sensor_discovery_payload();
    test_discovery_payload_escapes_name();
    return test_summary("test_mqtt_discovery");
}
