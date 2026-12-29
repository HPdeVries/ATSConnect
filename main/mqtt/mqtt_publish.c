#include "mqtt_publish.h"

#include "app_config.h"

#include <stdbool.h>
#include <stdio.h>

#include "event_vocab.h"
#include "fault_vocab.h"
#include "json_build.h"

/* Worst case every character of a 33-byte model name escapes to \u00XX (6
 * chars) -- generous but bounded, not a real-world size. */
#define NAME_ESC_CAP 200

static size_t clamp_written(int n, size_t out_cap)
{
    if (n < 0) {
        return 0;
    }
    size_t written = (size_t)n;
    return (written < out_cap) ? written : out_cap - 1;
}

const char *ats_mqtt_zone_state_payload(const ats_model_zone_t *z)
{
    return z->open ? "open" : "closed";
}

/* Renders the zone's area_mask as a plain JSON array of area numbers,
 * e.g. "[1,3]", or "[]" for a 24-hour zone (area_mask == 0) -- the
 * `always_active` field carries that fact explicitly rather than making
 * the caller infer it from an empty array. area_mask's bit layout (bit n
 * = area n+1) is the design notes; this is the one place left that
 * reads it directly; everything else already worked off area_mask before
 * this step too. */
static void format_areas_array(uint16_t area_mask, char *out, size_t out_cap)
{
    size_t o = 0;
    if (out_cap == 0) {
        return;
    }
    out[o++] = '[';
    bool first = true;
    for (int a = 1; a <= 16 && o + 4 < out_cap; a++) {
        if (area_mask & (1u << (a - 1))) {
            if (!first) {
                out[o++] = ',';
            }
            int n = snprintf(out + o, out_cap - o, "%d", a);
            o += (n > 0) ? (size_t)n : 0;
            first = false;
        }
    }
    if (o + 1 < out_cap) {
        out[o++] = ']';
    }
    out[o] = '\0';
}

size_t ats_mqtt_zone_attributes_payload(const ats_model_zone_t *z, char *out, size_t out_cap)
{
    char name_esc[NAME_ESC_CAP];
    ats_json_escape(z->name, name_esc, sizeof(name_esc));

    char areas_buf[64]; /* worst case 16 areas, "NN," each -- comfortably under 64 */
    format_areas_array(z->area_mask, areas_buf, sizeof(areas_buf));

    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);
    ats_json_appendf(&jb,
                      "{\"number\":%u,\"name\":\"%s\",\"areas\":%s,\"always_active\":%s,"
                      "\"reports_changes\":%s,"
                      "\"open\":%s,\"alarm\":%s,\"tamper\":%s,\"bypassed\":%s",
                      (unsigned)z->number, name_esc, areas_buf, z->area_mask == 0 ? "true" : "false",
                      z->reports_changes ? "true" : "false",
                      z->open ? "true" : "false", z->alarm ? "true" : "false",
                      z->tamper ? "true" : "false", z->bypassed ? "true" : "false");
    /* End-of-line resistance ("Panel status" plan) -- only present once a
     * diagnosis run has actually measured it; omitted, not published as
     * null/0, before that (a zero reading would look like a real short). */
    if (z->eol_known) {
        ats_json_appendf(&jb, ",\"eol_kohm\":%.1f", (double)z->eol_kohm);
    }
    ats_json_appendf(&jb, "}");
    return ats_json_buf_finish(&jb);
}

const char *ats_mqtt_zone_bypass_state_payload(const ats_model_zone_t *z)
{
    return z->bypassed ? "ON" : "OFF";
}

const char *ats_mqtt_zone_alarm_state_payload(const ats_model_zone_t *z)
{
    return z->alarm ? "ON" : "OFF";
}

const char *ats_mqtt_area_state_payload(const ats_model_area_t *a)
{
    /* the design's settled priority ladder, as far as the confirmed decode reaches:
     *   alarming -> triggered   <- bit 0, and it outranks armed: an area that
     *                            is both armed and in alarm must publish
     *                            `triggered`, since `armed_away` is the more
     *                            dangerous of the two errors
     *   entering -> pending     <- bit 4 = entry-time, Confirmed
     *   exiting  -> arming      <- bit 3 = exit-time, Confirmed
     *   armed    -> armed_away
     *   else     -> disarmed
     * `arming` outranks `armed_away` because bit 7 is set for the whole exit
     * delay -- without this test the two are the same
     * state and the building reads as armed while it is still walkable. */
    if (a->alarm) {
        return "triggered";      /* alarm outranks armed */
    }
    /* `pending` is deliberately NOT emitted, even though bit 4 = entry-time is
     * Confirmed and the model now carries it. It has no reliable way IN or
     * OUT: entry_time is written only by a poll, and the entry delay is a
     * settled state that the follow poll never visits, so on a
     * default install it would appear only if a poll happened to land inside
     * the delay -- and an alarm ending that delay would leave it stuck there,
     * since nothing but another poll clears it. Publishing a state that can
     * stick is worse than not publishing it. Enable this the moment the entry
     * delay joins the unsettled set, which is what the design's open retest
     * decides. The field is still published in the attributes, where a stale
     * value reads as information rather than as the area's current state. */
    if (a->armed && a->exit_time) {
        return "arming";
    }
    return a->armed ? "armed_away" : "disarmed";
}

size_t ats_mqtt_area_attributes_payload(const ats_model_area_t *a, char *out, size_t out_cap)
{
    char name_esc[NAME_ESC_CAP];
    ats_json_escape(a->name, name_esc, sizeof(name_esc));
    /* All four fields are now written from confirmed bits 
     * (measured 2026-08-27), so publishing them is fact rather than a confident
     * "false" -- which is why they were omitted until today. `status` (the raw
     * byte) stays out. */
    int n = snprintf(out, out_cap,
                      "{\"number\":%u,\"name\":\"%s\",\"armed\":%s,\"alarm\":%s,"
                      "\"exit_time\":%s,\"entry_time\":%s}",
                      (unsigned)a->number, name_esc, a->armed ? "true" : "false",
                      a->alarm ? "true" : "false",
                      a->exit_time ? "true" : "false", a->entry_time ? "true" : "false");
    return clamp_written(n, out_cap);
}

size_t ats_mqtt_panel_info_payload(const char *version_str, uint8_t addr, unsigned zone_count,
                                    unsigned area_count, char *out, size_t out_cap)
{
    char ver_esc[32];
    ats_json_escape(version_str, ver_esc, sizeof(ver_esc));
    int n = snprintf(out, out_cap, "{\"firmware\":\"%s\",\"address\":%u,\"zones\":%u,\"areas\":%u}",
                      ver_esc, (unsigned)addr, zone_count, area_count);
    return clamp_written(n, out_cap);
}

size_t ats_mqtt_clock_skew_payload(int32_t skew_seconds, char *out, size_t out_cap)
{
    int n = snprintf(out, out_cap, "%d", (int)skew_seconds);
    return clamp_written(n, out_cap);
}

/* Purely structural: which DATA byte (if any) holds the zone/area/user for
 * the handful of DATA1 codes whose field layout is actually confirmed
 *  -- everything else carries no area/zone/user,
 * deliberately: guessing would be worse than saying nothing (same
 * principle as the zone status byte's confirmed-vs-hypothesis split)
 * . Index is into ats_decoded_event_t.params (DATA2 onward, or DATA3
 * onward if escaped -- panel_events.c already did that shift when
 * decoding). This table has no opinion on the event's *name* or *class*
 * any more -- that's event_vocab.c's job now (the design notes hardening); the two
 * are independent (e.g. 0x0052 confirmed_alarm has no known zone/area/user
 * field, so it's absent here, but still gets a real name and class). */
typedef struct {
    uint16_t code;
    int      zone_idx;
    int      area_idx;
    int      user_idx;
} event_field_map_entry_t;

static const event_field_map_entry_t kEventFieldMap[] = {
    { 0x0000, 0, -1, -1 }, /* zone-in-alarm: DATA2 = zone */
    { 0x0002, 0, -1, -1 }, /* zone-alarm-restored: DATA2 = zone */
    { 0x0006, 0, -1, -1 }, /* zone-inhibited (bypassed): DATA2 = zone */
    { 0x0007, 0, -1, -1 }, /* zone-uninhibited (un-bypassed): DATA2 = zone */
    { 0x000B, -1, 2, 3 },  /* area-armed: DATA4 = area, DATA5 = user */
    { 0x000C, -1, 2, 3 },  /* area-disarmed: DATA4 = area, DATA5 = user */
    { 0x0008, -1, -1, 3 }, /* code-entered: DATA5 = user (DATA4 = keypad, not modeled) */
    { 0x0096, 0, -1, -1 }, /* zone-active (open): DATA2 = zone */
    { 0x0097, 0, -1, -1 }, /* zone-normal (closed): DATA2 = zone */
    { 0x0001, 0, -1, -1 }, /* zone-in-fault: DATA2 = zone -- measured 2026-08-27 */
    { 0x0003, 0, -1, -1 }, /* zone-fault-restored: DATA2 = zone */
    /* DATA2/DATA3 are 0xFF here, so zone_idx must stay -1 or it would read
     * zone 255. */
    { 0x0050, -1, 2, 3 },  /* burglar-cancel (generic alarm-cancel): DATA4 = area, DATA5 = user */
    { 0x004D, -1, 2, 3 },  /* area-disarmed-after-during-alarm -- measured 2026-08-27 */
    { 0x004E, -1, 2, 3 },  /* area-armed-automatically-by-tz -- layout inferred by family */
    { 0x004F, -1, 2, 3 },  /* area-disarmed-automatically-by-tz -- layout inferred */
    { 0x00D7, -1, 2, 3 },  /* area-armed-whilst-in-exit-time -- layout inferred */
    { 0x00D8, -1, 2, 3 },  /* area-disarmed-whilst-in-exit-time -- layout inferred */
};
#define EVENT_FIELD_MAP_COUNT (sizeof(kEventFieldMap) / sizeof(kEventFieldMap[0]))

static const event_field_map_entry_t *find_event_field_map(uint16_t code)
{
    for (unsigned i = 0; i < EVENT_FIELD_MAP_COUNT; i++) {
        if (kEventFieldMap[i].code == code) {
            return &kEventFieldMap[i];
        }
    }
    return NULL;
}

bool ats_mqtt_event_field_indices(uint16_t code, int *zone_idx, int *area_idx)
{
    const event_field_map_entry_t *e = find_event_field_map(code);
    if (e == NULL) {
        return false;
    }
    if (zone_idx != NULL) {
        *zone_idx = e->zone_idx;
    }
    if (area_idx != NULL) {
        *area_idx = e->area_idx;
    }
    return true;
}

int64_t ats_zone_stale_horizon_s(uint16_t poll_zone_s)
{
    int64_t floor_s = ATS_ZONE_STALE_AFTER_S;
    if (poll_zone_s == 0) {
        return floor_s;
    }
    int64_t derived = (int64_t)poll_zone_s * 3;
    return derived > floor_s ? derived : floor_s;
}

bool ats_zone_state_is_stale(const ats_model_zone_t *z, uint16_t poll_zone_s, int64_t age_s)
{
    if (z->reports_changes) {
        return false; /* event-driven: silence is meaningful, not stale */
    }
    if (z->source == ATS_MODEL_SOURCE_NONE) {
        return true;  /* never substantiated at all -- that change already withholds
                        * the state topic, and the entity must read that way */
    }
    return age_s > ats_zone_stale_horizon_s(poll_zone_s);
}

const char *ats_mqtt_event_class(uint16_t code)
{
    return ats_event_vocab_class(code);
}

/* model is never mutated here; ats_model_find_*()'s non-const signature is
 * for callers (discovery/events/poll) that need to write through the
 * result. This module only reads. */
static ats_panel_model_t *mutable_model(const ats_panel_model_t *model)
{
    return (ats_panel_model_t *)(uintptr_t)model;
}

size_t ats_mqtt_event_payload(const ats_decoded_event_t *ev, const ats_panel_model_t *model,
                               char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    /* Tier 1/2: no numeric `code`, no `raw` bytes, and `name`/`class`
     * are the product vocabulary (event_vocab.h) -- never the vendor's own
     * internal symbol (ev->name), which stays decoded (panel_events.c) for
     * the CONFIG_ATS_DEV_DIAGNOSTICS-gated log line in main.c, but is never
     * published here regardless of that flag. */
    const char *vocab_name = ats_event_vocab_name(ev->code);
    const char *vocab_class = ats_event_vocab_class(ev->code);

    const event_field_map_entry_t *map = find_event_field_map(ev->code);

    /* the two synthetic control-PIN events carry
     * ts_source:"device" -- they never came from the panel at all. */
    ats_json_appendf(&jb, "{\"ts\":\"%04u-%02u-%02uT%02u:%02u:%02u\",\"ts_source\":\"%s\",",
            (unsigned)ev->timestamp.year, (unsigned)ev->timestamp.month, (unsigned)ev->timestamp.day,
            (unsigned)ev->timestamp.hour, (unsigned)ev->timestamp.minute, (unsigned)ev->timestamp.second,
            ev->device_origin ? "device" : "panel");

    ats_json_appendf(&jb, "\"name\":\"%s\",\"class\":\"%s\",", vocab_name, vocab_class);

    if (map && map->area_idx >= 0) {
        uint8_t area = ev->params[map->area_idx];
        const ats_model_area_t *a = model ? ats_model_find_area(mutable_model(model), area) : NULL;
        if (a) {
            char esc[NAME_ESC_CAP];
            ats_json_escape(a->name, esc, sizeof(esc));
            ats_json_appendf(&jb, "\"area\":%u,\"area_id\":\"area_%u\",\"area_name\":\"%s\",", area, area, esc);
        } else {
            ats_json_appendf(&jb, "\"area\":%u,\"area_id\":\"area_%u\",\"area_name\":null,", area, area);
        }
    } else {
        ats_json_appendf(&jb, "\"area\":null,\"area_id\":null,\"area_name\":null,");
    }

    if (map && map->zone_idx >= 0) {
        uint16_t zone = ev->params[map->zone_idx];
        const ats_model_zone_t *z = model ? ats_model_find_zone(mutable_model(model), zone) : NULL;
        if (z) {
            char esc[NAME_ESC_CAP];
            ats_json_escape(z->name, esc, sizeof(esc));
            ats_json_appendf(&jb, "\"zone\":%u,\"zone_id\":\"zone_%u\",\"zone_name\":\"%s\",", zone, zone, esc);
        } else {
            ats_json_appendf(&jb, "\"zone\":%u,\"zone_id\":\"zone_%u\",\"zone_name\":null,", zone, zone);
        }
    } else {
        ats_json_appendf(&jb, "\"zone\":null,\"zone_id\":null,\"zone_name\":null,");
    }

    if (map && map->user_idx >= 0) {
        uint16_t user = ev->params[map->user_idx];
        const ats_model_user_t *u = model ? ats_model_find_user(mutable_model(model), user) : NULL;
        if (u) {
            char esc[NAME_ESC_CAP];
            ats_json_escape(u->name, esc, sizeof(esc));
            ats_json_appendf(&jb, "\"user\":%u,\"user_id\":\"user_%u\",\"user_name\":\"%s\",", user, user, esc);
        } else {
            ats_json_appendf(&jb, "\"user\":%u,\"user_id\":\"user_%u\",\"user_name\":null,", user, user);
        }
    } else {
        ats_json_appendf(&jb, "\"user\":null,\"user_id\":null,\"user_name\":null,");
    }

    /* control_user: a bridge-side control_auth.h identity, present only for
     * the synthetic control-PIN codes -- deliberately separate from the
     * panel-user triple just above, see ats_decoded_event_t's own comment. */
    if (ev->control_user && ev->control_user[0] != '\0') {
        char esc[NAME_ESC_CAP];
        ats_json_escape(ev->control_user, esc, sizeof(esc));
        ats_json_appendf(&jb, "\"control_user\":\"%s\",", esc);
    } else {
        ats_json_appendf(&jb, "\"control_user\":null,");
    }

    ats_json_appendf(&jb, "\"live\":%s}", ev->is_live ? "true" : "false");

    return ats_json_buf_finish(&jb);
}

size_t ats_mqtt_control_result_payload(const ats_datetime_t *ts, const char *action, const char *target_id,
                                        const char *result, const char *user, char *out, size_t out_cap)
{
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);

    ats_json_appendf(&jb,
                      "{\"ts\":\"%04u-%02u-%02uT%02u:%02u:%02u\",\"ts_source\":\"device\","
                      "\"action\":\"%s\",\"target_id\":\"%s\",\"result\":\"%s\",",
                      (unsigned)ts->year, (unsigned)ts->month, (unsigned)ts->day,
                      (unsigned)ts->hour, (unsigned)ts->minute, (unsigned)ts->second,
                      action, target_id, result);

    if (user && user[0] != '\0') {
        char esc[NAME_ESC_CAP];
        ats_json_escape(user, esc, sizeof(esc));
        ats_json_appendf(&jb, "\"user\":\"%s\"}", esc);
    } else {
        ats_json_appendf(&jb, "\"user\":null}");
    }

    return ats_json_buf_finish(&jb);
}

const char *ats_mqtt_fault_state_payload(const ats_model_fault_t *f)
{
    bool on = ats_fault_family_is_inverted(f->family) ? !f->active : f->active;
    return on ? "ON" : "OFF";
}

size_t ats_mqtt_supply_payload(bool supply_known, int32_t supply_mv, int32_t supply_ma, char *out, size_t out_cap)
{
    if (!supply_known) {
        return 0;
    }
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, out_cap);
    ats_json_appendf(&jb, "{\"voltage_mv\":%d,\"current_ma\":%d,\"on_battery\":%s}",
                      (int)supply_mv, (int)supply_ma, supply_ma == 0 ? "true" : "false");
    return ats_json_buf_finish(&jb);
}
