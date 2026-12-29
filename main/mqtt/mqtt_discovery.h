#pragma once

/* Home Assistant MQTT discovery.
 *Publishes retained discovery config messages so entities appear with no
 * YAML. Zones are always `binary_sensor`. Areas are `alarm_control_panel`
 * when `ctx->control_enabled` is true (both of the design's
 *  gates are the caller's job to check before setting this; this
 * module has no opinion on the build-time flag, it just trusts what it's
 * told) and plain `binary_sensor` otherwise, matching the design notes: "areas ->
 * alarm_control_panel (or binary_sensor when control is off)" -- a
 * control-capable entity on a read-only build would advertise a
 * capability that doesn't exist. Plus two panel-level `sensor` entities
 * (connection state, firmware version).
 *
 * "Panel status" plan, 2026-08-28, reverses this file's own earlier
 * decision to skip a clock-sync `button` ("a sync already runs
 * automatically once a day, so a manual trigger never had a real use
 * case") -- an operator legitimately wants to force one after changing
 * DST/timezone or right after first setup, same as the reference
 * HomeAssistant integration's own `ATSSyncClockButton` already does. Same
 * plan adds a second button ("Run diagnosis now") plus device-fault
 * `binary_sensor`s and two panel-supply `sensor`s.
 *
 * Portable C, no ESP-IDF dependency, host-testable. mqtt_client.c is the
 * only caller that actually publishes these; this module just builds the
 * payloads.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fault_vocab.h"
#include "mqtt_topics.h"
#include "panel_model.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char        device_id[ATS_MQTT_DEVICE_ID_LEN];
    const char *mqtt_base;        /* e.g. "atsc" */
    const char *discovery_prefix; /* config's ha_prefix, default "homeassistant" */
    const char *dev_name;         /* config's dev_name, e.g. "ATS Connect" */
    const char *sw_version;       /* panel firmware version string, e.g. "3001.0407.10" */
    bool        control_enabled;  /* BOTH of the design's gates already resolved by the caller -- see ats_mqtt_discovery_area_payload()'s own doc comment */
    /* Control PIN. `pin_set` is true if
     * ANY of config's 5 control_users has a PIN set; `pin_arm` is the
     * global control_pin_arm. Only consulted when control_enabled is also
     * true (an alarm_control_panel with a code makes no sense on a
     * binary_sensor); the caller may leave both false on a build/config
     * where they'd never be read anyway. */
    bool        pin_set;
    bool        pin_arm;
    /* Output ("uitgang") SET/RESET over MQTT --
     * app_config.h's control_output_enabled, deliberately a SEPARATE flag
     * from control_enabled above: outputs are gated by their own checkbox
     * only, never by the PIN/control-user layer. */
    bool        control_output_enabled;
} ats_mqtt_discovery_ctx_t;

/* Zone type -> HA binary_sensor device_class, protocol/the design notes.
 * Never NULL -- unrecognised types fall back to "opening" (HA's own
 * generic open/close class), since "unknown types must never break
 * anything" applies here just as much as to the model itself. */
const char *ats_mqtt_zone_device_class(uint8_t zone_type);

/* the single source of truth for which HA component
 * an area's discovery entity uses -- driven by `control_enabled` and
 * nothing else. Every place that needs the component string (both the
 * discovery topic in main.c, and this module's own payload-shape decision
 * inside ats_mqtt_discovery_area_payload()) calls this rather than keeping
 * an independent conditional. A topic/payload mismatch produces an entity
 * HA silently never tracks -- the real bug this exists to prevent (found
 * 2026-08-14: main.c hardcoded "binary_sensor" while this module already
 * switched the payload shape on control_enabled).
 *
 * Also doubles as the source of the "alternative" component to delete:
 * call with `!control_enabled` to get the one NOT in use. */
const char *ats_mqtt_discovery_area_component(bool control_enabled);

/* Each returns the length written (0 on overflow, matching
 * ats_json_buf_finish()'s contract). */
size_t ats_mqtt_discovery_zone_payload(const ats_mqtt_discovery_ctx_t *ctx, const ats_model_zone_t *z,
                                        char *out, size_t out_cap);
size_t ats_mqtt_discovery_area_payload(const ats_mqtt_discovery_ctx_t *ctx, const ats_model_area_t *a,
                                        char *out, size_t out_cap);
size_t ats_mqtt_discovery_panel_state_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap);
size_t ats_mqtt_discovery_panel_version_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap);

/* Zone bypass switch -- only meaningful (and only
 * ever called by main.c) when control is on; the caller is responsible for
 * publishing an empty retained payload to this same topic instead, when
 * control is off (the design's delete-on-toggle rule). Command topic is
 * the existing `zone/<n>/bypass/set`; state topic is the new dedicated
 * `zone/<n>/bypass/state` (mqtt_publish.h's ats_mqtt_zone_bypass_state_payload()) --
 * never a value_template into the zone attributes JSON. */
size_t ats_mqtt_discovery_zone_bypass_payload(const ats_mqtt_discovery_ctx_t *ctx, const ats_model_zone_t *z,
                                               char *out, size_t out_cap);

/* Output switch -- only meaningful (and only ever
 * called by main.c) when ctx->control_output_enabled is true; the caller
 * publishes an empty retained payload to this same topic instead when it's
 * off, same delete-on-toggle rule as the zone bypass switch above. `output`
 * is one of app_config.h's operator-entered output_list numbers, looped by
 * the caller from the model's outputs[] array (2026-09-02) rather than a
 * fixed range -- generic "Output N" names, no per-output name config.
 * Command topic is `output/<n>/set`; state topic is `output/<n>/state`,
 * reflecting the model's polled/ACK-derived state (ats_model_apply_output_status()). */
size_t ats_mqtt_discovery_output_payload(const ats_mqtt_discovery_ctx_t *ctx, uint8_t output,
                                          char *out, size_t out_cap);

/* Zone alarm latch, the alarm-latch design Stage 1 (D2) -- a second
 * `binary_sensor` per zone, published for every zone unconditionally (not
 * gated on zone type or control_enabled; it's a read-only sensor, and
 * 0x00/0x02 are generic, not fire-only). `device_class: "safety"` (ON =
 * unsafe). No `json_attributes_topic` -- the zone's own binary_sensor
 * already carries the attributes; duplicating them here doubles the
 * retained payload for no gain. State topic is `zone/<n>/alarm/state`
 * (mqtt_publish.h's ats_mqtt_zone_alarm_state_payload()), built with the
 * existing ats_mqtt_topic_zone() -- no new topic builder needed. */
size_t ats_mqtt_discovery_zone_alarm_payload(const ats_mqtt_discovery_ctx_t *ctx, const ats_model_zone_t *z,
                                              char *out, size_t out_cap);

/* "Panel clock skew" -- a diagnostic sensor for panel_clock.c's own
 * measurement: how far the panel's clock
 * had drifted, in seconds, at the moment of its last daily sync. A
 * dedicated topic rather than a value_template on an existing one -- unlike
 * firmware/state, this isn't part of any other payload. */
size_t ats_mqtt_discovery_panel_clock_skew_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap);

/* "Control result" -- diagnostic sensor for ats_mqtt_control_result_payload()'s
 * own topic (mqtt_publish.h). Only meaningful (and
 * only ever called by main.c) when control is on; the caller publishes an
 * empty retained payload to the same discovery topic instead when it's
 * off, same delete-on-toggle rule as the bypass switch above. */
size_t ats_mqtt_discovery_control_result_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap);

/* The important-events log -- two entities sharing
 * one filtered event stream:
 *
 * - An MQTT `event` entity ("Important event"), state_topic the NON-retained
 *   atsc/<id>/event/important -- the design's correctness requirement, an event
 *   entity must never be pointed at a retained topic or it replays on every
 *   HA restart. `event_types` comes from event_vocab.h's own generated
 *   list. `value_template` maps our `name` field to HA's required
 *   `event_type` rather than changing the payload shape; `json_attributes_topic`
 *   is the same topic, so zone_name/area_name/user_name etc. arrive as real
 *   attributes for free.
 * - A plain `sensor` ("Last important event"), state_topic the RETAINED
 *   atsc/<id>/event/important/last, with a value_template that formats the
 *   one-line "<ts> <name> (<zone/area>, <user>)" string HA-side (the
 *   firmware never reformats the JSON itself), capped at 255 chars (HA's
 *   own sensor state limit) -- the component's old ATSImportantEventSensor
 *   format, restored. */
size_t ats_mqtt_discovery_event_important_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap);
size_t ats_mqtt_discovery_event_important_sensor_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out,
                                                           size_t out_cap);

/* Device fault, "Panel status" plan, 2026-08-28: `binary_sensor`,
 * `device_class` from fault_vocab.h's own table, state topic
 * `fault/<family>/<subject>/state` (ats_mqtt_fault_state_payload()).
 * `entity_category: diagnostic`, matching every other bridge-health entity
 * in this file. Named "<Label> (device <n>)" -- there is no confirmed
 * mapping from a device number to a human name anywhere in this protocol
 * (the reference integration's own "16 = the panel" guess is explicitly
 * flagged unconfirmed there too), so this deliberately does not repeat
 * that guess as fact. */
size_t ats_mqtt_discovery_fault_payload(const ats_mqtt_discovery_ctx_t *ctx, ats_fault_family_t family,
                                         uint8_t subject, char *out, size_t out_cap);

/* Panel supply voltage/current, "Panel status" plan -- two `sensor`
 * entities reading panel_diag.c's `panel/supply` topic
 * (ats_mqtt_supply_payload()) via value_template, matching the pattern
 * ats_mqtt_discovery_panel_version_payload() already uses to pluck one
 * field out of a shared JSON topic rather than adding a dedicated one per
 * field. The current sensor also carries `on_battery` as a
 * json_attributes_topic attribute -- confirmed on the 4001 that
 * current_ma reads exactly 0 with mains disconnected while the panel keeps
 * running, so a separate binary_sensor for it would be redundant. */
size_t ats_mqtt_discovery_supply_voltage_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap);
size_t ats_mqtt_discovery_supply_current_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap);

/* "Run diagnosis now" / "Sync panel clock now" -- two `button` entities,
 * the first use of that HA MQTT component in this product. Command topics
 * `system/run_diagnosis/set` / `system/sync_clock/set`, payload_press
 * "PRESS" (HA's own default). Deliberately NOT wired through
 * mqtt_control.h's ats_mqtt_control_parse()/CONFIG_ATS_ENABLE_CONTROL gate
 * -- both buttons are read-only-adjacent (a diagnosis run) or change no
 * security state and grant no access (a clock write with no arm/disarm
 * effect), same reasoning the reference integration's own
 * ATSSyncClockButton documents, so they must stay available on every
 * build/config regardless of whether the security-control feature is
 * compiled in or switched on. `entity_category` "diagnostic" for the
 * diagnosis button, "config" for the clock button -- matching the
 * reference integration's own categorisation of each. */
size_t ats_mqtt_discovery_run_diagnosis_button_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out,
                                                        size_t out_cap);
size_t ats_mqtt_discovery_sync_clock_button_payload(const ats_mqtt_discovery_ctx_t *ctx, char *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
