#pragma once

/* MQTT payload construction. Pure data transformation
 * (model/event -> string); no I/O, no MQTT client dependency. The caller
 * (mqtt_client.c) is what actually publishes these to a topic.
 * Portable C, no ESP-IDF dependency, host-testable.
 */

#include <stddef.h>
#include <stdint.h>

#include "ats_datetime.h"
#include "panel_events.h"
#include "panel_model.h"

#ifdef __cplusplus
extern "C" {
#endif

/* "open"/"closed" -- a static string, never NULL, safe to publish directly. */
const char *ats_mqtt_zone_state_payload(const ats_model_zone_t *z);

/* JSON attributes for the zone's json_attributes_topic -- the design's
 *  disclosure hardening: `areas` (a plain array of area numbers,
 * derived from the internal area_mask bitmask) and `always_active` (true
 * for a 24-hour zone, area_mask == 0) replace the raw `area_mask`; the raw
 * `type`/`status` bytes are dropped entirely (`type` keeps
 * selecting the HA device class internally, it just stops being
 * published; `status` is superseded by the named `open`/`alarm`/`tamper`/
 * `bypassed` booleans, which were already published alongside it).
 * `reports_changes` is true when the zone has `print-unseals`
 * set and therefore drives `open`/`closed` from live events rather than
 * polling/the boot seed -- lets a customer see why a door never changes,
 * and an installer see which zones still need flagging.
 * the design notes is the customer-facing description.
 * Returns the length written. */
size_t ats_mqtt_zone_attributes_payload(const ats_model_zone_t *z, char *out, size_t out_cap);

/* "ON"/"OFF" -- the zone bypass switch's own dedicated state topic
 * (`zone/<n>/bypass/state`), deliberately NOT a
 * value_template into the attributes JSON above: that payload is reshaped
 * by a later step, and a template pointing into it would break silently.
 * `bypassed` stays in the attributes too -- same fact, different consumer. */
const char *ats_mqtt_zone_bypass_state_payload(const ats_model_zone_t *z);

/* "ON"/"OFF" -- the zone's LATCHED alarm state (the alarm-latch design,
 * Stage 1). Driven by `z->alarm` (0x00 zone-in-alarm sets it, 0x02
 * zone-alarm-restored clears it) and deliberately NOT by `z->open`
 * (0x96/0x97, the physical contact): a zone can physically restore while
 * the panel still considers the alarm active, and this topic is what keeps
 * that distinction visible in Home Assistant instead of only in
 * `zone/<n>/attributes`, which drives no entity state or automation. */
const char *ats_mqtt_zone_alarm_state_payload(const ats_model_zone_t *z);

/* "armed_away"/"disarmed" -- the design notes only confirms bit 7
 * (armed); "arming"/"triggered" from the topic table have no
 * confirmed signal to derive them from yet, so this function never
 * produces them. */
const char *ats_mqtt_area_state_payload(const ats_model_area_t *a);

/* `status` (the raw byte) dropped -- `armed` is the only
 * confirmed bit, already published alongside it. */
size_t ats_mqtt_area_attributes_payload(const ats_model_area_t *a, char *out, size_t out_cap);

/* "connected" / "disconnected" / "connecting" -- the three values the
 * panel/state topic carries, derived from ats_panel_state_t
 * by the caller (main.c), not this module -- mqtt/ doesn't know about
 * panel_session's state enum, only about strings and payloads. */
size_t ats_mqtt_panel_info_payload(const char *version_str, uint8_t addr, unsigned zone_count,
                                    unsigned area_count, char *out, size_t out_cap);

/* Plain signed integer, seconds -- how far the panel's own clock had
 * drifted from the trusted wall-clock value at the moment this sync
 * measured it (positive = panel was running fast).
 * Not JSON-wrapped, matching the zone/area state
 * topics' own "just the value" convention rather than panel/info's JSON
 * shape -- a plain numeric HA sensor wants the bare value, no
 * value_template needed. Returns the length written. */
size_t ats_mqtt_clock_skew_payload(int32_t skew_seconds, char *out, size_t out_cap);

/* The product vocabulary's class for this event -- "alarm", "tamper",
 * "arm", "disarm", "trouble", "access", "system", or "other"
 * (event_vocab.h). Never NULL. Thin
 * wrapper kept for API stability -- callers (main.c) don't need to know
 * this is backed by event_vocab.c rather than computed here. */
/* the design's staleness horizon: how old a zone's open/closed value may get
 * before the bridge stops asserting it.
 *
 * Derived from the poll interval rather than fixed, because a fixed horizon
 * plus a configurable interval flaps: set poll_zone_s to 900 and the zone
 * would alternate between fresh and stale forever. Three intervals is the
 * margin this project already uses for the panel keepalive
 *  -- one missed refresh is noise, three is a pattern -- with
 * ATS_ZONE_STALE_AFTER_S as the floor and as the whole answer when polling
 * is off, where the boot seed is the only refresh a zone ever gets. */
int64_t ats_zone_stale_horizon_s(uint16_t poll_zone_s);

/* Whether zone `z`'s open/closed value should now be published as
 * unavailable. `age_s` is seconds since it was last substantiated.
 *
 * A zone with `reports_changes` set NEVER goes stale, and that exemption is
 * not optional: its state is event-driven, events arrive only on change, so a
 * door that stays shut for a week is still correctly "closed" -- absence of
 * news IS the news there. Expiring those would put every quiet door in the
 * building on unavailable overnight, which is a worse error than the one this
 * horizon exists to fix.
 *
 * Known limit, worth not rediscovering: that same exemption means a panel
 * whose event stream dies while the link stays up ("The event
 * stream stopped") leaves flagged zones frozen and available. That is a
 * link-level fault and wants a link-level check, not a zone-level one. */
bool ats_zone_state_is_stale(const ats_model_zone_t *z, uint16_t poll_zone_s, int64_t age_s);

const char *ats_mqtt_event_class(uint16_t code);

/* Which ats_decoded_event_t.params index (if any) holds this event's zone and
 * area number; -1 for "this event has none". Returns false for a code with no
 * confirmed layout at all.
 *
 * Exposed so that deciding *which entity an event touches* has exactly one
 * source. It used to be duplicated: panel_events.c switched on codes to update
 * the model, and main.c switched on the same codes to mark entities for MQTT
 * republish. On 2026-08-27 five arm/disarm codes, burglar-cancel and the zone
 * fault pair were added to the first list and not the second, so the model
 * updated correctly while Home Assistant never heard about it -- an area
 * disarmed during an alarm stayed armed on the dashboard. Two lists that must
 * agree and nothing making them agree. */
bool ats_mqtt_event_field_indices(uint16_t code, int *zone_idx, int *area_idx);

/* The full event JSON payload, hardened shape (ts,
 * ts_source, name, class, area/area_id/area_name, zone/zone_id/zone_name,
 * user/user_id/user_name, live). `name`/`class` are the product
 * vocabulary (event_vocab.h), never the vendor's internal symbol or a
 * numeric code -- both `code` and `raw` are gone.
 * `model` resolves the area/zone/user *_name fields; NULL-safe (renders
 * without names). Returns the length written. */
size_t ats_mqtt_event_payload(const ats_decoded_event_t *ev, const ats_panel_model_t *model,
                               char *out, size_t out_cap);

/* `atsc/<id>/control/result` -- the outcome of the
 * last control command, since HA's alarm_control_panel has no channel to
 * report a rejected code back and silence would be indistinguishable from
 * a dead panel link. `action` is "arm"/"disarm"/"bypass"/"unbypass",
 * `target_id` is "area_<n>"/"zone_<n>", `result` is one of "accepted",
 * "bad_pin", "locked_out", "not_permitted", "failed" -- all fixed
 * vocabulary the caller (main.c) already has as string literals, not
 * validated here. `user` is the name of the control_auth.h user whose PIN
 * authorized (or, for not_permitted, matched but wasn't authorized for this
 * area) the request -- NULL when no identity was established (bad_pin,
 * locked_out, or the feature is off), emitted as JSON `null` rather than an
 * empty string so a dashboard can tell "no PIN configured" apart from an
 * (impossible) empty name. ts_source is always "device": this topic is
 * never the panel's own timestamp, even for "accepted"/"failed" (the panel
 * protocol has no per-command acknowledgement text to timestamp against).
 * Returns the length written. */
size_t ats_mqtt_control_result_payload(const ats_datetime_t *ts, const char *action, const char *target_id,
                                        const char *result, const char *user, char *out, size_t out_cap);

/* "ON"/"OFF" for a device fault entity ("Panel status" plan, 2026-08-28) --
 * flips the sense for ATS_FAULT_FAMILY_OFFLINE via
 * ats_fault_family_is_inverted() (that family's HA entity reads ON when the
 * device is present, the opposite of every other family), so callers never
 * have to remember the polarity exception themselves. */
const char *ats_mqtt_fault_state_payload(const ats_model_fault_t *f);

/* `panel/supply` -- panel_diag.c's on-demand/boot diagnostic read (CMD 0x25
 * TABLE=0x72): `{"voltage_mv":...,"current_ma":...,
 * "on_battery":...}`. `on_battery` is `current_ma == 0` -- the reading
 * reads exactly 0 with mains disconnected while the panel keeps running,
 * confirmed on the 4001 (carried from an earlier Python client's own
 * finding, coordinator.py). Takes the three primitive values rather than
 * `const ats_panel_model_t *` deliberately -- that struct is tens of KB
 * (128 zones + 128 faults, model/panel_model.h) and the ESP-IDF caller
 * (mqtt_publisher.c) only ever has these three fields copied out under the
 * model mutex; a model-shaped parameter would invite constructing or
 * passing a full model on a 6 KB task stack just to read three ints.
 * Returns the length written, 0 if `!supply_known` (nothing to publish
 * yet). */
size_t ats_mqtt_supply_payload(bool supply_known, int32_t supply_mv, int32_t supply_ma, char *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
