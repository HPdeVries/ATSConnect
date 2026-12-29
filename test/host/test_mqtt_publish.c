/* mqtt_publish.c's payload construction, the design's
 * disclosure hardening. No JSON parser available
 * host-side (deliberately -- see json_build.h's own doc comment on why
 * this project hand-builds JSON instead of pulling in a library), so
 * correctness is checked with exact strings for the simple payloads and
 * targeted substring checks for the more complex ones (event, discovery).
 */

#include <string.h>

#include "app_config.h"
#include "mqtt_publish.h"
#include "test_util.h"

static void test_zone_state_payload(void)
{
    ats_model_zone_t z;
    memset(&z, 0, sizeof(z));
    z.open = false;
    EXPECT(strcmp(ats_mqtt_zone_state_payload(&z), "closed") == 0);
    z.open = true;
    EXPECT(strcmp(ats_mqtt_zone_state_payload(&z), "open") == 0);
}

static void test_zone_attributes_payload(void)
{
    ats_model_zone_t z;
    memset(&z, 0, sizeof(z));
    z.number = 1;
    strcpy(z.name, "Hall Closet");
    z.type = 0x0D;      /* internal only -- must never appear in the payload */
    z.area_mask = 0x0001;
    z.status = 0x63;    /* internal only -- superseded by the named booleans below */
    z.tamper = false;
    z.bypassed = false;
    z.reports_changes = false;

    char out[320];
    ats_mqtt_zone_attributes_payload(&z, out, sizeof(out));
    EXPECT(strstr(out, "\"number\":1") != NULL);
    EXPECT(strstr(out, "\"name\":\"Hall Closet\"") != NULL);
    EXPECT(strstr(out, "\"areas\":[1]") != NULL);
    EXPECT(strstr(out, "\"always_active\":false") != NULL);
    EXPECT(strstr(out, "\"reports_changes\":false") != NULL);
    EXPECT(strstr(out, "\"open\":false") != NULL);
    EXPECT(strstr(out, "\"tamper\":false") != NULL);
    /* Tier 1: none of these ever appear again. */
    EXPECT(strstr(out, "\"type\"") == NULL);
    EXPECT(strstr(out, "\"area_mask\"") == NULL);
    EXPECT(strstr(out, "\"status\"") == NULL);
}

/* a print-unseals zone's `reports_changes`
 * attribute must read true, so a customer/installer can see why it tracks
 * live rather than a poll/boot seed. */
static void test_zone_attributes_payload_reports_changes_true(void)
{
    ats_model_zone_t z;
    memset(&z, 0, sizeof(z));
    z.number = 3;
    strcpy(z.name, "Kitchen");
    z.area_mask = 0x0004;
    z.reports_changes = true;

    char out[320];
    ats_mqtt_zone_attributes_payload(&z, out, sizeof(out));
    EXPECT(strstr(out, "\"reports_changes\":true") != NULL);
}

static void test_zone_attributes_payload_multi_area(void)
{
    /* areas 1 and 3 -- bit 0 and bit 2 of area_mask. */
    ats_model_zone_t z;
    memset(&z, 0, sizeof(z));
    z.number = 3;
    strcpy(z.name, "Kitchen");
    z.area_mask = 0x0005;

    char out[320];
    ats_mqtt_zone_attributes_payload(&z, out, sizeof(out));
    EXPECT(strstr(out, "\"areas\":[1,3]") != NULL);
    EXPECT(strstr(out, "\"always_active\":false") != NULL);
}

static void test_zone_attributes_payload_24h_zone(void)
{
    /* area_mask == 0 -- a 24-hour zone, the design's
     * "responds whether or not the system is armed" case. */
    ats_model_zone_t z;
    memset(&z, 0, sizeof(z));
    z.number = 34;
    strcpy(z.name, "Fire Attic");
    z.area_mask = 0x0000;

    char out[320];
    ats_mqtt_zone_attributes_payload(&z, out, sizeof(out));
    EXPECT(strstr(out, "\"areas\":[]") != NULL);
    EXPECT(strstr(out, "\"always_active\":true") != NULL);
}

/* "Panel status" plan, 2026-08-28: EOL resistance only appears once a
 * diagnosis run has actually measured it -- omitted, not published as
 * null/0, before that (a zero reading would look like a real short). */
static void test_zone_attributes_payload_eol(void)
{
    ats_model_zone_t z;
    memset(&z, 0, sizeof(z));
    z.number = 1;
    strcpy(z.name, "Hall Closet");
    z.area_mask = 0x0001;

    char out[320];
    ats_mqtt_zone_attributes_payload(&z, out, sizeof(out));
    EXPECT(strstr(out, "\"eol_kohm\"") == NULL);

    z.eol_known = true;
    z.eol_kohm = 4.7f;
    ats_mqtt_zone_attributes_payload(&z, out, sizeof(out));
    EXPECT(strstr(out, "\"eol_kohm\":4.7") != NULL);
}

static void test_zone_bypass_state_payload(void)
{
    /* the switch's own dedicated state topic, plain
     * ON/OFF, never JSON -- separate from bypassed in the attributes JSON. */
    ats_model_zone_t z;
    memset(&z, 0, sizeof(z));
    z.bypassed = false;
    EXPECT(strcmp(ats_mqtt_zone_bypass_state_payload(&z), "OFF") == 0);
    z.bypassed = true;
    EXPECT(strcmp(ats_mqtt_zone_bypass_state_payload(&z), "ON") == 0);
}

static void test_zone_alarm_state_payload(void)
{
    /* the alarm-latch design Stage 1 -- the LATCHED alarm, driven by.
 * alarm, and explicitly NOT by .open: a zone can be physically
     * closed/restored while the panel still considers the alarm active
     * (0x97 does not clear it, only 0x02 does), and this is the regression
     * guard for that distinction. */
    ats_model_zone_t z;
    memset(&z, 0, sizeof(z));
    z.open = true;
    z.alarm = false;
    EXPECT(strcmp(ats_mqtt_zone_alarm_state_payload(&z), "OFF") == 0);
    z.open = false;
    z.alarm = true;
    EXPECT(strcmp(ats_mqtt_zone_alarm_state_payload(&z), "ON") == 0);
}

static void test_area_state_payload(void)
{
    ats_model_area_t a;
    memset(&a, 0, sizeof(a));
    a.armed = false;
    EXPECT(strcmp(ats_mqtt_area_state_payload(&a), "disarmed") == 0);
    a.armed = true;
    EXPECT(strcmp(ats_mqtt_area_state_payload(&a), "armed_away") == 0);

    /* the design's ladder: `arming` outranks `armed_away`, because bit 7 is set for
     * the whole exit delay -- without this test the two are the same state
     * and the building reads as armed while it is still walkable. */
    a.exit_time = true;
    EXPECT(strcmp(ats_mqtt_area_state_payload(&a), "arming") == 0);

    /* Alarm outranks everything: an area that is both armed and in alarm must
     * publish `triggered`, since `armed_away` is the more dangerous error. */
    a.alarm = true;
    EXPECT(strcmp(ats_mqtt_area_state_payload(&a), "triggered") == 0);
    a.armed = false;
    EXPECT(strcmp(ats_mqtt_area_state_payload(&a), "triggered") == 0);  /* a 24-hour zone alarms while disarmed */
    a.alarm = false;
    a.armed = true;

    /* `pending` is deliberately not emitted: entry_time is poll-only and the
     * entry delay is a settled state, so the state could stick. */
    a.exit_time = false;
    a.entry_time = true;
    EXPECT(strcmp(ats_mqtt_area_state_payload(&a), "armed_away") == 0);
    a.entry_time = false;

    /* exit_time without armed is not a state the panel produces; if it ever
     * appears it must not read as `arming`. */
    a.armed = false;
    EXPECT(strcmp(ats_mqtt_area_state_payload(&a), "disarmed") == 0);
}

static void test_area_attributes_payload(void)
{
    ats_model_area_t a;
    memset(&a, 0, sizeof(a));
    a.number = 2;
    strcpy(a.name, "Verdieping");
    a.status = 0x80; /* internal only -- must never appear in the payload */
    a.armed = true;

    char out[320];
    ats_mqtt_area_attributes_payload(&a, out, sizeof(out));
    EXPECT(strstr(out, "\"number\":2") != NULL);
    EXPECT(strstr(out, "\"name\":\"Verdieping\"") != NULL);
    EXPECT(strstr(out, "\"armed\":true") != NULL);
    EXPECT(strstr(out, "\"exit_time\":false") != NULL);
    /* alarm and entry_time joined on 2026-08-27, once bits 0 and 4 were
     * confirmed and the model started writing them -- before that they would
     * have read as a confident `false` for something unknown. */
    EXPECT(strstr(out, "\"alarm\":false") != NULL);
    EXPECT(strstr(out, "\"entry_time\":false") != NULL);
    EXPECT(strstr(out, "\"status\"") == NULL);

    a.exit_time = true;
    ats_mqtt_area_attributes_payload(&a, out, sizeof(out));
    EXPECT(strstr(out, "\"exit_time\":true") != NULL);
}

static void test_panel_info_payload(void)
{
    char out[128];
    ats_mqtt_panel_info_payload("3001.0407.10", 1, 7, 3, out, sizeof(out));
    EXPECT(strstr(out, "\"firmware\":\"3001.0407.10\"") != NULL);
    EXPECT(strstr(out, "\"address\":1") != NULL);
    EXPECT(strstr(out, "\"zones\":7") != NULL);
    EXPECT(strstr(out, "\"areas\":3") != NULL);
}

static void test_clock_skew_payload(void)
{
    /* Plain integer, not JSON -- a numeric HA sensor's state_topic wants the
     * bare value, same convention as zone/area state ("open"/"armed_away"). */
    char out[16];
    size_t n = ats_mqtt_clock_skew_payload(90, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strcmp(out, "90") == 0);

    ats_mqtt_clock_skew_payload(-60, out, sizeof(out));
    EXPECT(strcmp(out, "-60") == 0);

    ats_mqtt_clock_skew_payload(0, out, sizeof(out));
    EXPECT(strcmp(out, "0") == 0);
}

/* ats_mqtt_event_class() is a thin wrapper over event_vocab.c's own 7-value
 * classification as of the design notes -- see
 * test_event_vocab.c for thorough coverage of the underlying table. This
 * just pins that the wrapper actually delegates, with a couple of values
 * that changed meaning from the pre-step-16 5-bucket scheme. */
static void test_event_class(void)
{
    EXPECT(strcmp(ats_mqtt_event_class(0x0000), "alarm") == 0);
    EXPECT(strcmp(ats_mqtt_event_class(0x0002), "alarm") == 0); /* restore now shares its trigger's class, not its own "restore" bucket */
    EXPECT(strcmp(ats_mqtt_event_class(0x000B), "arm") == 0);
    EXPECT(strcmp(ats_mqtt_event_class(0x000C), "disarm") == 0);
    EXPECT(strcmp(ats_mqtt_event_class(0x0008), "access") == 0); /* was "code" pre-step-16 */
    EXPECT(strcmp(ats_mqtt_event_class(0xFF48), "system") == 0); /* was "other" pre-step-16 -- now curated (service_connected) */
    EXPECT(strcmp(ats_mqtt_event_class(0x9999), "other") == 0);  /* genuinely unmapped */
    /* piece 4: 0x96/0x97 must never read as
     * class "alarm" -- main.c's /alarm republish gate is a plain class
     * string compare, so this is what actually keeps a door-open event off
     * that topic even independent of main.c's own explicit code check. */
    EXPECT(strcmp(ats_mqtt_event_class(0x0096), "other") == 0);
    EXPECT(strcmp(ats_mqtt_event_class(0x0097), "other") == 0);
}

static ats_panel_model_t make_example_model(void)
{
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_zone_config(&m, 34, "Fire Attic", 0x43, 0x0000, false);
    ats_model_put_area_config(&m, 2, "Verdieping");
    ats_model_put_user(&m, 21, "Test Person");
    return m;
}

/* the design's own captured fixture: area-armed, area 2, no user
 * (network-triggered). */
static ats_decoded_event_t make_area_armed_event(void)
{
    ats_decoded_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.timestamp.year = 2026; ev.timestamp.month = 8; ev.timestamp.day = 12;
    ev.timestamp.hour = 13; ev.timestamp.minute = 45; ev.timestamp.second = 58;
    ev.code = 0x000B;
    ev.params[0] = 0x02; ev.params[1] = 0x00; /* DATA2/3: resulting mask 0x0002 */
    ev.params[2] = 2;                          /* DATA4: area 2 */
    ev.params[3] = 0;                           /* DATA5: user 0 = remote */
    ev.is_live = true;
    return ev;
}

static void test_event_payload_area_armed_known_area(void)
{
    ats_panel_model_t m = make_example_model();
    ats_decoded_event_t ev = make_area_armed_event();

    char out[640];
    size_t n = ats_mqtt_event_payload(&ev, &m, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"ts\":\"2026-08-12T13:45:58\"") != NULL);
    EXPECT(strstr(out, "\"ts_source\":\"panel\"") != NULL);
    EXPECT(strstr(out, "\"name\":\"area_armed\"") != NULL); /* product vocabulary, not the vendor symbol in ev->name */
    EXPECT(strstr(out, "\"class\":\"arm\"") != NULL);
    EXPECT(strstr(out, "\"area\":2,\"area_id\":\"area_2\",\"area_name\":\"Verdieping\"") != NULL);
    EXPECT(strstr(out, "\"zone\":null,\"zone_id\":null,\"zone_name\":null") != NULL);
    /* user 0 -- has no name, but the number/id are still populated, not null */
    EXPECT(strstr(out, "\"user\":0,\"user_id\":\"user_0\",\"user_name\":null") != NULL);
    /* control_user is a SEPARATE field (a bridge-side control_auth.h
     * identity, never set on a real panel event) -- null here, not
     * conflated with the panel-user triple just checked above. */
    EXPECT(strstr(out, "\"control_user\":null") != NULL);
    EXPECT(strstr(out, "\"live\":true") != NULL);
    /* Tier 1: gone for good. */
    EXPECT(strstr(out, "\"code\"") == NULL);
    EXPECT(strstr(out, "\"raw\"") == NULL);
}

/* the three synthetic control-PIN events carry
 * ts_source:"device" -- they never came from the panel. */
static void test_event_payload_device_origin_ts_source(void)
{
    ats_decoded_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.timestamp.year = 2026; ev.timestamp.month = 8; ev.timestamp.day = 15;
    ev.timestamp.hour = 21; ev.timestamp.minute = 4; ev.timestamp.second = 16;
    ev.code = 0xF000; /* control_pin_rejected */
    ev.is_live = true;
    ev.device_origin = true;

    char out[512];
    size_t n = ats_mqtt_event_payload(&ev, NULL, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"ts_source\":\"device\"") != NULL);
    EXPECT(strstr(out, "\"name\":\"control_pin_rejected\"") != NULL);
    EXPECT(strstr(out, "\"class\":\"access\"") != NULL);
    EXPECT(strstr(out, "\"control_user\":null") != NULL); /* bad_pin never establishes an identity */
}

/* control_area_not_permitted (0xF002, the 5-user model's new outcome) DOES
 * carry an identity -- the PIN matched, it just wasn't authorized for this
 * area. */
static void test_event_payload_control_area_not_permitted_carries_user(void)
{
    ats_decoded_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.timestamp.year = 2026; ev.timestamp.month = 8; ev.timestamp.day = 30;
    ev.code = 0xF002; /* control_area_not_permitted */
    ev.is_live = true;
    ev.device_origin = true;
    ev.control_user = "Alice";

    char out[512];
    size_t n = ats_mqtt_event_payload(&ev, NULL, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"name\":\"control_area_not_permitted\"") != NULL);
    EXPECT(strstr(out, "\"control_user\":\"Alice\"") != NULL);
}

static void test_control_result_payload(void)
{
    ats_datetime_t ts;
    memset(&ts, 0, sizeof(ts));
    ts.year = 2026; ts.month = 8; ts.day = 14;
    ts.hour = 21; ts.minute = 4; ts.second = 16;

    char out[256];
    size_t n = ats_mqtt_control_result_payload(&ts, "disarm", "area_1", "accepted", "Alice", out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"ts\":\"2026-08-14T21:04:16\"") != NULL);
    EXPECT(strstr(out, "\"ts_source\":\"device\"") != NULL);
    EXPECT(strstr(out, "\"action\":\"disarm\"") != NULL);
    EXPECT(strstr(out, "\"target_id\":\"area_1\"") != NULL);
    EXPECT(strstr(out, "\"result\":\"accepted\"") != NULL);
    EXPECT(strstr(out, "\"user\":\"Alice\"") != NULL);
}

static void test_control_result_payload_null_user(void)
{
    ats_datetime_t ts;
    memset(&ts, 0, sizeof(ts));

    char out[256];
    size_t n = ats_mqtt_control_result_payload(&ts, "disarm", "area_1", "bad_pin", NULL, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"result\":\"bad_pin\"") != NULL);
    EXPECT(strstr(out, "\"user\":null") != NULL);
}

/* "Panel status" plan, 2026-08-28. */
static void test_fault_state_payload(void)
{
    ats_model_fault_t f;
    memset(&f, 0, sizeof(f));
    f.family = ATS_FAULT_FAMILY_DGP_TAMPER;
    f.subject = 1;

    f.active = false;
    EXPECT(strcmp(ats_mqtt_fault_state_payload(&f), "OFF") == 0);
    f.active = true;
    EXPECT(strcmp(ats_mqtt_fault_state_payload(&f), "ON") == 0);

    /* ras_offline is inverted: entity ON means the device is present, so.
 * active=true (device seen going offline) must publish OFF. */
    ats_model_fault_t online;
    memset(&online, 0, sizeof(online));
    online.family = ATS_FAULT_FAMILY_RAS_OFFLINE;
    online.subject = 1;
    online.active = true; /* "offline" fault raised */
    EXPECT(strcmp(ats_mqtt_fault_state_payload(&online), "OFF") == 0);
    online.active = false; /* restored -- back online */
    EXPECT(strcmp(ats_mqtt_fault_state_payload(&online), "ON") == 0);
}

static void test_supply_payload(void)
{
    char out[128];
    EXPECT_EQ_U(ats_mqtt_supply_payload(false, 0, 0, out, sizeof(out)), 0); /* not known yet -- nothing to publish */

    size_t n = ats_mqtt_supply_payload(true, 13400, 884, out, sizeof(out));
    EXPECT(n > 0);
    EXPECT(strstr(out, "\"voltage_mv\":13400") != NULL);
    EXPECT(strstr(out, "\"current_ma\":884") != NULL);
    EXPECT(strstr(out, "\"on_battery\":false") != NULL);

    /* Confirmed on the 4001: current_ma reads exactly 0 with mains
     * disconnected while the panel keeps running -- the on-battery signal. */
    ats_mqtt_supply_payload(true, 12706, 0, out, sizeof(out));
    EXPECT(strstr(out, "\"on_battery\":true") != NULL);
}

static void test_event_payload_zone_alarm_unknown_zone(void)
{
    ats_panel_model_t m = make_example_model();
    ats_decoded_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.code = 0x0000; /* zone-in-alarm */
    ev.params[0] = 99; /* zone 99 -- not in this model */
    ev.is_live = false;

    char out[640];
    ats_mqtt_event_payload(&ev, &m, out, sizeof(out));
    EXPECT(strstr(out, "\"name\":\"zone_alarm\"") != NULL);
    EXPECT(strstr(out, "\"class\":\"alarm\"") != NULL);
    EXPECT(strstr(out, "\"zone\":99,\"zone_id\":\"zone_99\",\"zone_name\":null") != NULL);
    EXPECT(strstr(out, "\"area\":null,\"area_id\":null,\"area_name\":null") != NULL);
    EXPECT(strstr(out, "\"live\":false") != NULL);
}

/* 0x0006/0x0007 (zone bypass/un-bypass) previously had
 * no kEventFieldMap entry, so /event always published zone:null for a
 * bypass -- found live 2026-08-15 alongside the missing model-mutation
 * wiring (panel_events.c). DATA2 = zone, same as zone-in-alarm. */
static void test_event_payload_zone_bypassed_known_zone(void)
{
    ats_panel_model_t m = make_example_model();
    ats_decoded_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.code = 0x0006; /* zone-inhibited (bypassed) */
    ev.params[0] = 34; /* Fire Attic, in make_example_model() */
    ev.is_live = true;

    char out[640];
    ats_mqtt_event_payload(&ev, &m, out, sizeof(out));
    EXPECT(strstr(out, "\"name\":\"zone_bypassed\"") != NULL);
    EXPECT(strstr(out, "\"class\":\"trouble\"") != NULL);
    EXPECT(strstr(out, "\"zone\":34,\"zone_id\":\"zone_34\",\"zone_name\":\"Fire Attic\"") != NULL);
    EXPECT(strstr(out, "\"live\":true") != NULL);
}

/* An internal name/vendor-symbol change must never affect the published
 * payload -- ats_mqtt_event_payload() looks up the vocabulary purely by
 * `ev->code`, never by `ev->name`. Uses a genuinely unmapped code so the
 * "other" fallback is exercised too. */
static void test_event_payload_unmapped_code_falls_back_to_other(void)
{
    ats_decoded_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.code = 0x9999;
    ev.is_live = true;

    char out[640];
    ats_mqtt_event_payload(&ev, NULL, out, sizeof(out));
    EXPECT(strstr(out, "\"name\":\"other\"") != NULL);
    EXPECT(strstr(out, "\"class\":\"other\"") != NULL);
    EXPECT(strstr(out, "\"area\":null,\"area_id\":null,\"area_name\":null") != NULL);
    EXPECT(strstr(out, "\"zone\":null,\"zone_id\":null,\"zone_name\":null") != NULL);
    EXPECT(strstr(out, "\"user\":null,\"user_id\":null,\"user_name\":null") != NULL);
}

static void test_event_payload_special_chars_escaped_in_names(void)
{
    /* A model name containing a quote must come out escaped, not break the
     * JSON -- exercised via area-armed with a deliberately awkward name. */
    ats_panel_model_t m;
    ats_model_init(&m);
    ats_model_put_area_config(&m, 2, "Say \"hi\"");
    ats_decoded_event_t armed = make_area_armed_event();

    char out[640];
    ats_mqtt_event_payload(&armed, &m, out, sizeof(out));
    EXPECT(strstr(out, "\"area_name\":\"Say \\\"hi\\\"\"") != NULL);
}

/* One list, not two. main.c marks entities for MQTT republish from this same
 * map, so a code taught to the model without being taught here updates
 * internally and never reaches Home Assistant -- which is exactly what
 * happened on 2026-08-27 to an area disarmed during an alarm. */
static void test_event_field_indices_cover_every_model_touching_code(void)
{
    static const struct { uint16_t code; bool zone; bool area; } expect[] = {
        { 0x0000, true,  false },  /* zone-in-alarm */
        { 0x0002, true,  false },  /* zone-alarm-restored */
        { 0x0001, true,  false },  /* zone-in-fault -> tamper */
        { 0x0003, true,  false },  /* zone-fault-restored */
        { 0x0006, true,  false },  /* bypassed */
        { 0x0007, true,  false },  /* un-bypassed */
        { 0x0096, true,  false },  /* zone open */
        { 0x0097, true,  false },  /* zone closed */
        { 0x000B, false, true  },  /* area-armed */
        { 0x000C, false, true  },  /* area-disarmed */
        { 0x004D, false, true  },  /* disarmed after/during alarm */
        { 0x004E, false, true  },
        { 0x004F, false, true  },
        { 0x00D7, false, true  },
        { 0x00D8, false, true  },
        { 0x0050, false, true  },  /* burglar-cancel clears the area alarm */
    };
    for (unsigned i = 0; i < sizeof(expect) / sizeof(expect[0]); i++) {
        int z = -1, a = -1;
        EXPECT(ats_mqtt_event_field_indices(expect[i].code, &z, &a));
        EXPECT((z >= 0) == expect[i].zone);
        EXPECT((a >= 0) == expect[i].area);
    }
}

static void test_burglar_cancel_has_no_zone_index(void)
{
    /* DATA2/DATA3 are 0xFF on this event, so a zone index here would
     * mark zone 255 on every alarm cancel. */
    int z = -1, a = -1;
    EXPECT(ats_mqtt_event_field_indices(0x0050, &z, &a));
    EXPECT(z < 0);
    EXPECT(a >= 0);
}

/* the design's staleness horizon. */
static ats_model_zone_t stale_zone(bool reports_changes, ats_model_source_t src)
{
    ats_model_zone_t z;
    memset(&z, 0, sizeof(z));
    z.number = 1;
    z.reports_changes = reports_changes;
    z.source = src;
    return z;
}

static void test_stale_horizon_derives_from_the_poll_interval(void)
{
    /* A fixed horizon plus a configurable interval flaps: set poll_zone_s to
     * 900 and the zone would alternate between fresh and stale forever. */
    EXPECT(ats_zone_stale_horizon_s(0) == ATS_ZONE_STALE_AFTER_S);
    EXPECT(ats_zone_stale_horizon_s(60) == ATS_ZONE_STALE_AFTER_S);   /* floor still wins */
    EXPECT(ats_zone_stale_horizon_s(600) == 1800);                     /* 3 intervals */
    EXPECT(ats_zone_stale_horizon_s(900) == 2700);
}

static void test_flagged_zone_never_goes_stale(void)
{
    /* The exemption that is not optional. A flagged zone is event-driven and
     * events arrive only on change, so a door shut for a week is still
     * correctly "closed" -- expiring those would put every quiet door in the
     * building on unavailable overnight. */
    ats_model_zone_t z = stale_zone(true, ATS_MODEL_SOURCE_POLL);
    EXPECT(!ats_zone_state_is_stale(&z, 0, 7 * 24 * 3600));
}

static void test_unflagged_zone_expires_after_the_horizon(void)
{
    ats_model_zone_t z = stale_zone(false, ATS_MODEL_SOURCE_POLL);
    EXPECT(!ats_zone_state_is_stale(&z, 0, ATS_ZONE_STALE_AFTER_S));      /* exactly at it: still fresh */
    EXPECT(ats_zone_state_is_stale(&z, 0, ATS_ZONE_STALE_AFTER_S + 1));

    /* With polling on, the horizon moves out with it and a normal cadence
     * never trips: 600 s interval, 1800 s horizon. */
    EXPECT(!ats_zone_state_is_stale(&z, 600, 1200));
    EXPECT(ats_zone_state_is_stale(&z, 600, 1801));
}

static void test_never_substantiated_zone_is_stale_immediately(void)
{
    /* Source NONE means discovery has not even been followed by the seed
     * poll. that change already withholds the state topic there; the entity must read
     * unavailable rather than sit on a confident default. */
    ats_model_zone_t z = stale_zone(false, ATS_MODEL_SOURCE_NONE);
    EXPECT(ats_zone_state_is_stale(&z, 0, 0));
}

int main(void)
{
    test_zone_state_payload();
    test_zone_attributes_payload();
    test_zone_attributes_payload_reports_changes_true();
    test_zone_attributes_payload_multi_area();
    test_zone_attributes_payload_24h_zone();
    test_zone_attributes_payload_eol();
    test_zone_bypass_state_payload();
    test_zone_alarm_state_payload();
    test_area_state_payload();
    test_area_attributes_payload();
    test_panel_info_payload();
    test_clock_skew_payload();
    test_event_class();
    test_event_payload_area_armed_known_area();
    test_event_payload_zone_alarm_unknown_zone();
    test_event_payload_zone_bypassed_known_zone();
    test_event_payload_unmapped_code_falls_back_to_other();
    test_event_payload_special_chars_escaped_in_names();
    test_event_payload_device_origin_ts_source();
    test_event_payload_control_area_not_permitted_carries_user();
    test_control_result_payload();
    test_control_result_payload_null_user();
    test_fault_state_payload();
    test_supply_payload();
    test_event_field_indices_cover_every_model_touching_code();
    test_burglar_cancel_has_no_zone_index();
    test_stale_horizon_derives_from_the_poll_interval();
    test_flagged_zone_never_goes_stale();
    test_unflagged_zone_expires_after_the_horizon();
    test_never_substantiated_zone_is_stale_immediately();
    return test_summary("test_mqtt_publish");
}
