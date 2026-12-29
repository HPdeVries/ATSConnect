#include "mqtt_discovery.h"

#include <string.h>

#include "event_vocab.h"
#include "json_build.h"

/* Zone type -> HA binary_sensor device_class, the design's own table
 * verbatim -- a pragmatic mapping from how these types are actually used in
 * the two real installations this project has seen (the interior PIRs
 * happen to be type 0x02, his entry doors type 0x0D), not a literal
 * decoding of the vendor's generic enum labels (the design's
 * ZONE_TYPES; type 0x02's own vendor label is "Ingeschakeld alarm", not
 * "motion"). Expect this table to grow -- keep it one data table, not
 * scattered if/switch logic. */
typedef struct {
    uint8_t     zone_type;
    const char *device_class;
} zone_class_entry_t;

static const zone_class_entry_t kZoneClassMap[] = {
    { 0x43, "smoke" },  /* Branddetector */
    { 0x0D, "door" },   /* Inloop-/uitloopalarm geen inschakelcontrole */
    { 0x0E, "door" },   /* Volg. ingang geen inschakelcontrole */
    { 0x02, "motion" }, /* Ingeschakeld alarm (the interior PIRs) */
    { 0x03, "motion" }, /* Inloop-/uitloopalarm */
};
#define ZONE_CLASS_MAP_COUNT (sizeof(kZoneClassMap) / sizeof(kZoneClassMap[0]))

const char *ats_mqtt_discovery_area_component(bool control_enabled)
{
    return control_enabled ? "alarm_control_panel" : "binary_sensor";
}

const char *ats_mqtt_zone_device_class(uint8_t zone_type)
{
    for (unsigned i = 0; i < ZONE_CLASS_MAP_COUNT; i++) {
        if (kZoneClassMap[i].zone_type == zone_type) {
            return kZoneClassMap[i].device_class;
        }
    }
    return "opening"; /* generic open/close -- unknown types must never break anything */
}

/* Every discovery payload ends the same way: availability wiring plus the
 * shared HA `device` object that groups every entity under one device
 * registry entry ("all under one HA device keyed by device ID"). */
/* `extra_avail` (may be NULL) is a SECOND availability topic this entity also
 * depends on -- the design's per-zone staleness. With one topic HA takes the
 * simple `availability_topic` form; with two it needs the list form plus
 * `availability_mode: all`, because the default (`latest`) would let whichever
 * topic published most recently win, and "the bridge is online" would keep
 * overriding "this zone's value has expired". */
static void append_availability_and_device_ex(ats_json_buf_t *jb, const ats_mqtt_discovery_ctx_t *ctx,
                                               const char *extra_avail)
{
    char avail_topic[160];
    ats_mqtt_topic_join(ctx->mqtt_base, ctx->device_id, "availability", avail_topic, sizeof(avail_topic));

    if (extra_avail != NULL) {
        char name_esc2[128];
        ats_json_escape(ctx->dev_name, name_esc2, sizeof(name_esc2));
        char ver_esc2[32];
        ats_json_escape(ctx->sw_version, ver_esc2, sizeof(ver_esc2));
        ats_json_appendf(jb,
                          "\"availability_mode\":\"all\","
                          "\"availability\":[{\"topic\":\"%s\",\"payload_available\":\"online\","
                          "\"payload_not_available\":\"offline\"},"
                          "{\"topic\":\"%s\",\"payload_available\":\"online\","
                          "\"payload_not_available\":\"offline\"}],"
                          "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"%s\","
                          "\"manufacturer\":\"ATS Connect\",\"model\":\"ATS Classic bridge\","
                          "\"sw_version\":\"%s\"}}",
                          avail_topic, extra_avail, ctx->device_id, name_esc2, ver_esc2);
        return;
    }

    char name_esc[128];
    ats_json_escape(ctx->dev_name, name_esc, sizeof(name_esc));
    char ver_esc[32];
    ats_json_escape(ctx->sw_version, ver_esc, sizeof(ver_esc));

    ats_json_appendf(jb,
                      "\"availability_topic\":\"%s\",\"payload_available\":\"online\","
                      "\"payload_not_available\":\"offline\","
                      "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"%s\","
                      "\"manufacturer\":\"ATS Connect\",\"model\":\"ATS Classic bridge\","
                      "\"sw_version\":\"%s\"}}",
                      avail_topic, ctx->device_id, name_esc, ver_esc);
}

static void append_availability_and_device(ats_json_buf_t *jb, const ats_mqtt_discovery_ctx_t *ctx)
{
    append_availability_and_device_ex(jb, ctx, NULL);
}

size_t ats_mqtt_discovery_zone_payload(const ats_mqtt_discovery_ctx_t *ctx, const ats_model_zone_t *z,
                                        char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char name_esc[128];
    ats_json_escape(z->name, name_esc, sizeof(name_esc));

    char state_topic[160], attr_topic[160];
    ats_mqtt_topic_zone(ctx->mqtt_base, ctx->device_id, z->number, "state", state_topic, sizeof(state_topic));
    ats_mqtt_topic_zone(ctx->mqtt_base, ctx->device_id, z->number, "attributes", attr_topic, sizeof(attr_topic));

    ats_json_appendf(&jb,
                      "{\"name\":\"%s\",\"unique_id\":\"%s_zone_%u\","
                      "\"state_topic\":\"%s\",\"payload_on\":\"open\",\"payload_off\":\"closed\","
                      "\"device_class\":\"%s\",\"json_attributes_topic\":\"%s\",",
                      name_esc, ctx->device_id, (unsigned)z->number, state_topic,
                      ats_mqtt_zone_device_class(z->type), attr_topic);
    /* this entity is unavailable while its value is stale, on top of
     * the device-wide availability. Only the open/closed sensor gets it --
     * the zone's alarm and bypass entities are latched/event-driven and do
     * not expire with the poll. */
    char zone_avail[160];
    ats_mqtt_topic_zone(ctx->mqtt_base, ctx->device_id, z->number, "availability", zone_avail, sizeof(zone_avail));
    append_availability_and_device_ex(&jb, ctx, zone_avail);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_area_payload(const ats_mqtt_discovery_ctx_t *ctx, const ats_model_area_t *a,
                                        char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char name_esc[128];
    ats_json_escape(a->name, name_esc, sizeof(name_esc));

    char state_topic[160], attr_topic[160];
    ats_mqtt_topic_area(ctx->mqtt_base, ctx->device_id, a->number, "state", state_topic, sizeof(state_topic));
    ats_mqtt_topic_area(ctx->mqtt_base, ctx->device_id, a->number, "attributes", attr_topic, sizeof(attr_topic));

    /* the payload shape is driven by the SAME helper that
     * decides the discovery topic's component (main.c), not an independent
     * check of ctx->control_enabled -- the two can never disagree because
     * there is only one function making this decision anywhere. */
    bool is_alarm_panel = (strcmp(ats_mqtt_discovery_area_component(ctx->control_enabled), "alarm_control_panel") == 0);
    if (is_alarm_panel) {
        /* alarm_control_panel -- payload_arm_away/
         * payload_disarm are set explicitly to our own wire vocabulary
         * ("armed_away"/"disarmed") rather than left at HA's own defaults
         * ("ARM_AWAY"/"DISARM"), since the command_topic payload has to
         * match exactly what mqtt_control.c's parser (main/mqtt/
         * mqtt_control.c) accepts -- the design's own documented
         * values. `code`/`code_arm_required`/`code_disarm_required`/
         * `command_template` depend on whether a PIN is set
         *  -- see the two branches below. `supported_features` is
         * explicit, not omitted -- HA's MQTT alarm_control_panel defaults to
         * all six arm modes (away, home, night, vacation, custom bypass,
         * trigger) when the field is absent, and the panel only knows
         * armed/disarmed (even `arming`/`triggered`
         * can't be reported honestly yet, since the area STATUS byte's bits
         * other than bit 7 are undecoded). Advertising modes we cannot
         * honour is the same dishonest-capability problem the design notes already
         * guards against elsewhere (never subscribe-and-ignore a command
         * topic). */
        char command_topic[160];
        ats_mqtt_topic_area(ctx->mqtt_base, ctx->device_id, a->number, "set", command_topic, sizeof(command_topic));
        ats_json_appendf(&jb,
                          "{\"name\":\"%s\",\"unique_id\":\"%s_area_%u\","
                          "\"state_topic\":\"%s\",\"command_topic\":\"%s\","
                          "\"payload_arm_away\":\"armed_away\",\"payload_disarm\":\"disarmed\","
                          "\"state_armed_away\":\"armed_away\",\"state_disarmed\":\"disarmed\",",
                          name_esc, ctx->device_id, (unsigned)a->number, state_topic, command_topic);
        if (ctx->pin_set) {
            /* `REMOTE_CODE`, never the literal PIN --
             * that would publish it retained to homeassistant/#, readable
             * by anyone with broker access forever, strictly worse than no
             * PIN at all. `command_template`'s available variables are
             * exactly `action` and `code` (HA's own alarm_control_panel.mqtt
             * docs); mqtt_control.c's split_action_code() parses the result
             * back apart. `code_arm_required` follows control_pin_arm --
             * arming is ungated by default; disarm is always
             * gated once a PIN exists. */
            ats_json_appendf(&jb,
                              "\"code\":\"REMOTE_CODE\","
                              "\"code_arm_required\":%s,\"code_disarm_required\":true,"
                              "\"command_template\":\"{{ action }}:{{ code }}\",",
                              ctx->pin_arm ? "true" : "false");
        } else {
            /* No `code` field: the panel protocol has no per-action user
             * code, so there is nothing honest to
             * ask HA to collect. `code_arm_required`/`code_disarm_required`
             * MUST be explicit `false` here, not omitted -- HA's MQTT
             * alarm_control_panel defaults both to `true`, so leaving them
             * out does not mean "no code required", it means HA prompts for
             * one with nothing configured to check it against ("Beveiligen
             * vereist een code", found live 2026-08-15). */
            ats_json_appendf(&jb, "\"code_arm_required\":false,\"code_disarm_required\":false,");
        }
        ats_json_appendf(&jb,
                          "\"supported_features\":[\"arm_away\"],"
                          "\"json_attributes_topic\":\"%s\",",
                          attr_topic);
    } else {
        /* binary_sensor -- control_enabled is off (either gate)
 * , so no command_topic exists at all: publishing one would
         * advertise a capability this build/config doesn't actually have. */
        ats_json_appendf(&jb,
                          "{\"name\":\"%s\",\"unique_id\":\"%s_area_%u\","
                          "\"state_topic\":\"%s\",\"payload_on\":\"armed_away\",\"payload_off\":\"disarmed\","
                          "\"json_attributes_topic\":\"%s\",",
                          name_esc, ctx->device_id, (unsigned)a->number, state_topic, attr_topic);
    }
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_zone_bypass_payload(const ats_mqtt_discovery_ctx_t *ctx, const ats_model_zone_t *z,
                                               char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char name_esc[128];
    ats_json_escape(z->name, name_esc, sizeof(name_esc));

    /* command topic is the existing zone/<n>/bypass/set;
     * state topic is a NEW dedicated zone/<n>/bypass/state, never a
     * value_template into the zone's attributes JSON (that payload is
     * reshaped by a later step, and a template into it would break silently). */
    char command_topic[160], state_topic[160];
    ats_mqtt_topic_zone_bypass(ctx->mqtt_base, ctx->device_id, z->number, "set", command_topic, sizeof(command_topic));
    ats_mqtt_topic_zone_bypass(ctx->mqtt_base, ctx->device_id, z->number, "state", state_topic, sizeof(state_topic));

    /* Named "<zone name> Bypass", distinct from the zone's own binary_sensor
     * entity name -- both live under the same HA device, and an unqualified
     * duplicate name for two different entities would be confusing in the
     * entity list. */
    ats_json_appendf(&jb,
                      "{\"name\":\"%s Bypass\",\"unique_id\":\"%s_zone_%u_bypass\","
                      "\"command_topic\":\"%s\",\"state_topic\":\"%s\","
                      "\"payload_on\":\"ON\",\"payload_off\":\"OFF\","
                      "\"state_on\":\"ON\",\"state_off\":\"OFF\",\"icon\":\"mdi:shield-off-outline\",",
                      name_esc, ctx->device_id, (unsigned)z->number, command_topic, state_topic);
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_output_payload(const ats_mqtt_discovery_ctx_t *ctx, uint8_t output,
                                          char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char command_topic[160], state_topic[160];
    ats_mqtt_topic_output(ctx->mqtt_base, ctx->device_id, output, "set", command_topic, sizeof(command_topic));
    ats_mqtt_topic_output(ctx->mqtt_base, ctx->device_id, output, "state", state_topic, sizeof(state_topic));

    /* No name/type config exists per output, just an operator-entered
     * number (app_config.h's output_list) -- "Output N" is the whole name.
     * `state_topic` reflects the model's polled/ACK-derived state, not
     * `optimistic` -- see this function's own header comment. */
    ats_json_appendf(&jb,
                      "{\"name\":\"Output %u\",\"unique_id\":\"%s_output_%u\","
                      "\"command_topic\":\"%s\",\"state_topic\":\"%s\","
                      "\"payload_on\":\"ON\",\"payload_off\":\"OFF\","
                      "\"state_on\":\"ON\",\"state_off\":\"OFF\",\"icon\":\"mdi:electric-switch\",",
                      (unsigned)output, ctx->device_id, (unsigned)output, command_topic, state_topic);
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_zone_alarm_payload(const ats_mqtt_discovery_ctx_t *ctx, const ats_model_zone_t *z,
                                              char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char name_esc[128];
    ats_json_escape(z->name, name_esc, sizeof(name_esc));

    char state_topic[160];
    ats_mqtt_topic_zone(ctx->mqtt_base, ctx->device_id, z->number, "alarm/state", state_topic, sizeof(state_topic));

    /* Named "<zone name> Alarm", distinct from the zone's own binary_sensor
     * entity name -- same reasoning as the bypass switch's own " Bypass"
     * suffix above: both live under the same HA device. */
    ats_json_appendf(&jb,
                      "{\"name\":\"%s Alarm\",\"unique_id\":\"%s_zone_%u_alarm\","
                      "\"state_topic\":\"%s\",\"payload_on\":\"ON\",\"payload_off\":\"OFF\","
                      "\"device_class\":\"safety\",",
                      name_esc, ctx->device_id, (unsigned)z->number, state_topic);
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_panel_state_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char state_topic[160];
    ats_mqtt_topic_join(ctx->mqtt_base, ctx->device_id, "panel/state", state_topic, sizeof(state_topic));

    ats_json_appendf(&jb, "{\"name\":\"Panel link\",\"unique_id\":\"%s_panel_state\",\"state_topic\":\"%s\",",
                      ctx->device_id, state_topic);
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_panel_version_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char info_topic[160];
    ats_mqtt_topic_join(ctx->mqtt_base, ctx->device_id, "panel/info", info_topic, sizeof(info_topic));

    /* Plucked out of panel/info's JSON via a value_template rather than a
     * dedicated topic -- one less retained topic to keep in sync. */
    ats_json_appendf(&jb,
                      "{\"name\":\"Panel firmware\",\"unique_id\":\"%s_panel_version\","
                      "\"state_topic\":\"%s\",\"value_template\":\"{{ value_json.firmware }}\",",
                      ctx->device_id, info_topic);
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_panel_clock_skew_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char skew_topic[160];
    ats_mqtt_topic_join(ctx->mqtt_base, ctx->device_id, "panel/clock_skew", skew_topic, sizeof(skew_topic));

    /* entity_category "diagnostic" -- this is a bridge-health number, not
     * part of the alarm itself, same reasoning HA's own docs give for that
     * category. state_class "measurement" lets HA's long-term statistics
     * graph it like any other numeric sensor. */
    ats_json_appendf(&jb,
                      "{\"name\":\"Panel clock skew\",\"unique_id\":\"%s_panel_clock_skew\","
                      "\"state_topic\":\"%s\",\"unit_of_measurement\":\"s\","
                      "\"state_class\":\"measurement\",\"entity_category\":\"diagnostic\","
                      "\"icon\":\"mdi:clock-alert-outline\",",
                      ctx->device_id, skew_topic);
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_control_result_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char result_topic[160];
    ats_mqtt_topic_join(ctx->mqtt_base, ctx->device_id, "control/result", result_topic, sizeof(result_topic));

    /* value_template plucks just `result` for the entity's own state
     * (accepted/bad_pin/locked_out/not_permitted/failed); ts/action/
     * target_id arrive as attributes via json_attributes_topic on the same
     * topic, same pattern as the important-event entity. */
    ats_json_appendf(&jb,
                      "{\"name\":\"Control result\",\"unique_id\":\"%s_control_result\","
                      "\"state_topic\":\"%s\",\"value_template\":\"{{ value_json.result }}\","
                      "\"json_attributes_topic\":\"%s\",\"entity_category\":\"diagnostic\","
                      "\"icon\":\"mdi:lock-question\",",
                      ctx->device_id, result_topic, result_topic);
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_event_important_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char topic[160];
    ats_mqtt_topic_join(ctx->mqtt_base, ctx->device_id, "event/important", topic, sizeof(topic));

    /* our own `name` field already is HA's required event type, so
     * a value_template maps it across rather than reshaping the payload --
     * /event and /event/important must stay byte-identical in structure.
     * json_attributes_topic points at the same (non-retained) topic so
     * zone_name/area_name/user_name etc. arrive as attributes with no
     * extra topic to keep in sync.
     *
     * The template MUST render to a JSON object with a literal `event_type`
     * key -- HA's MQTT event platform re-parses the template's OUTPUT as
     * JSON and looks for that exact key (https://www.home-assistant.io/
     * integrations/event.mqtt/: "value_template ... render... to a valid
     * JSON payload"). A bare `{{ value_json.name }}` renders to an
     * unquoted string like `area_armed`, which is not valid JSON at all --
     * found live 2026-08-15: the entity's state showed "Onbekend"
     * (Unknown) and the History graph never left it, even though real
     * arm/disarm events were reaching /event/important the whole time
     * (json_attributes_topic has no template and re-reads the topic's raw
     * JSON directly, which is why attributes still worked while state
     * silently never did). `{'event_type': value_json.name} | tojson`
     * produces the required `{"event_type":"area_armed"}` shape. */
    ats_json_appendf(&jb,
                      "{\"name\":\"Important event\",\"unique_id\":\"%s_event_important\","
                      "\"state_topic\":\"%s\","
                      "\"value_template\":\"{{ {'event_type': value_json.name} | tojson }}\","
                      "\"json_attributes_topic\":\"%s\",\"entity_category\":\"diagnostic\","
                      "\"event_types\":[",
                      ctx->device_id, topic, topic);

    /* generated from event_vocab.c's own table, never hand-copied --
     * an event whose type isn't in this list simply doesn't register in HA,
     * with no error anywhere obvious, so two independently maintained
     * copies is the one failure mode worth designing out entirely. */
    const char *names[40];
    size_t      n = ats_event_vocab_important_names(names, sizeof(names) / sizeof(names[0]));
    for (size_t i = 0; i < n; i++) {
        ats_json_appendf(&jb, "%s\"%s\"", i ? "," : "", names[i]);
    }
    ats_json_appendf(&jb, "],");

    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_event_important_sensor_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out,
                                                           size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char topic[160];
    ats_mqtt_topic_join(ctx->mqtt_base, ctx->device_id, "event/important/last", topic, sizeof(topic));

    /* the component's old ATSImportantEventSensor format,
     * "<ts> <name> (<zone/area>, <user>)", restored -- but computed HA-side
     * via this value_template rather than by the firmware, since the
     * firmware never reformats the JSON it publishes elsewhere. A
     * single Jinja expression so `| truncate` (HA's own 255-char sensor
     * state limit) covers the whole result, not just a trailing piece of
     * it. `zone_name`/`area_name` are never both set for one event (the design's
     * event payload), and the user suffix is dropped entirely when no user
     * is known -- network/remote actions log user 0 with no name
     * (coordinator.py's own _event_detail(), the component this restores). */
    const char *value_template =
        "{{ (value_json.ts ~ ' ' ~ value_json.name ~ "
        "((' (' ~ (value_json.zone_name or value_json.area_name) ~ "
        "((', ' ~ value_json.user_name) if value_json.user_name else '')) ~ ')' "
        "if (value_json.zone_name or value_json.area_name) else '')) "
        "| truncate(255, True, '') }}";

    ats_json_appendf(&jb,
                      "{\"name\":\"Last important event\",\"unique_id\":\"%s_event_important_last\","
                      "\"state_topic\":\"%s\",\"value_template\":\"%s\","
                      "\"entity_category\":\"diagnostic\",",
                      ctx->device_id, topic, value_template);
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

/* Human label per family -- "Panel status" plan. Deliberately separate from
 * fault_vocab.c's own ats_fault_family_name() (the stable short name used in
 * topics/unique_ids): that name is a wire-stable identifier, this is
 * display text, and the two are allowed to diverge (e.g. "battery_low" ->
 * "Battery low"). */
static const char *fault_family_label(ats_fault_family_t family)
{
    switch (family) {
    case ATS_FAULT_FAMILY_DGP_MAINS:           return "Mains";
    case ATS_FAULT_FAMILY_DGP_BATTERY_LOW:     return "Battery low";
    case ATS_FAULT_FAMILY_DGP_BATTERY_MISSING: return "Battery missing";
    case ATS_FAULT_FAMILY_DGP_FUSE:            return "Fuse";
    case ATS_FAULT_FAMILY_DGP_TAMPER:          return "Tamper";
    case ATS_FAULT_FAMILY_HLL_MAINS:           return "Mains";
    case ATS_FAULT_FAMILY_HLL_BATTERY_LOW:     return "Battery low";
    case ATS_FAULT_FAMILY_HLL_FUSE:            return "Fuse";
    case ATS_FAULT_FAMILY_HLL_TAMPER:          return "Tamper";
    case ATS_FAULT_FAMILY_RAS_TAMPER:          return "Keypad tamper";
    case ATS_FAULT_FAMILY_RAS_OFFLINE:         return "Keypad online";
    default:                                   return "Fault";
    }
}

size_t ats_mqtt_discovery_fault_payload(const ats_mqtt_discovery_ctx_t *ctx, ats_fault_family_t family,
                                         uint8_t subject, char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char state_topic[160];
    ats_mqtt_topic_fault(ctx->mqtt_base, ctx->device_id, ats_fault_family_name(family), subject,
                          "state", state_topic, sizeof(state_topic));

    ats_json_appendf(&jb,
                      "{\"name\":\"%s (device %u)\",\"unique_id\":\"%s_fault_%s_%u\","
                      "\"state_topic\":\"%s\",\"payload_on\":\"ON\",\"payload_off\":\"OFF\","
                      "\"device_class\":\"%s\",\"entity_category\":\"diagnostic\",",
                      fault_family_label(family), (unsigned)subject, ctx->device_id,
                      ats_fault_family_name(family), (unsigned)subject, state_topic,
                      ats_fault_family_device_class(family));
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_supply_voltage_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char topic[160];
    ats_mqtt_topic_join(ctx->mqtt_base, ctx->device_id, "panel/supply", topic, sizeof(topic));

    ats_json_appendf(&jb,
                      "{\"name\":\"Panel supply voltage\",\"unique_id\":\"%s_panel_supply_voltage\","
                      "\"state_topic\":\"%s\",\"value_template\":\"{{ (value_json.voltage_mv / 1000) | round(2) }}\","
                      "\"unit_of_measurement\":\"V\",\"device_class\":\"voltage\","
                      "\"state_class\":\"measurement\",\"entity_category\":\"diagnostic\",",
                      ctx->device_id, topic);
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_supply_current_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char topic[160];
    ats_mqtt_topic_join(ctx->mqtt_base, ctx->device_id, "panel/supply", topic, sizeof(topic));

    /* `on_battery` rides along as a json_attributes_topic attribute rather
     * than a dedicated binary_sensor -- current_ma reads exactly 0 with
     * mains disconnected while the panel keeps running (confirmed on the
     * 4001), so it is already a complete signal without a second entity. */
    ats_json_appendf(&jb,
                      "{\"name\":\"Panel supply current\",\"unique_id\":\"%s_panel_supply_current\","
                      "\"state_topic\":\"%s\",\"value_template\":\"{{ value_json.current_ma }}\","
                      "\"json_attributes_topic\":\"%s\","
                      "\"unit_of_measurement\":\"mA\",\"device_class\":\"current\","
                      "\"state_class\":\"measurement\",\"entity_category\":\"diagnostic\",",
                      ctx->device_id, topic, topic);
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_run_diagnosis_button_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out,
                                                        size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char command_topic[160];
    ats_mqtt_topic_join(ctx->mqtt_base, ctx->device_id, "system/run_diagnosis/set", command_topic,
                        sizeof(command_topic));

    ats_json_appendf(&jb,
                      "{\"name\":\"Run diagnosis\",\"unique_id\":\"%s_run_diagnosis\","
                      "\"command_topic\":\"%s\",\"payload_press\":\"PRESS\","
                      "\"entity_category\":\"diagnostic\",\"icon\":\"mdi:stethoscope\",",
                      ctx->device_id, command_topic);
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_discovery_sync_clock_button_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    char command_topic[160];
    ats_mqtt_topic_join(ctx->mqtt_base, ctx->device_id, "system/sync_clock/set", command_topic,
                        sizeof(command_topic));

    ats_json_appendf(&jb,
                      "{\"name\":\"Sync panel clock\",\"unique_id\":\"%s_sync_clock\","
                      "\"command_topic\":\"%s\",\"payload_press\":\"PRESS\","
                      "\"entity_category\":\"config\",\"icon\":\"mdi:clock-check-outline\",",
                      ctx->device_id, command_topic);
    append_availability_and_device(&jb, ctx);

    return ats_json_buf_finish(&jb);
}
