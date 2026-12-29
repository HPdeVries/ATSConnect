#pragma once

/* NVS-backed configuration, schema. Namespace "ats".
 *
 * Only panel_addr / panel_pass are actually consumed yet (the design notes steps
 * 1-4: link + panel session). The rest of the schema is stored here now
 * because the design notes is already decision-complete and it is pure data -- adding a
 * field later would mean touching this file again anyway, so the full shape
 * is captured once. Nothing outside app_config reads the not-yet-used
 * fields.
 */

#include <stdbool.h>
#include <stdint.h>

#include "ats_hostname.h"
#include "control_auth.h"
#include "notify_rules.h"
#include "panel_model.h" /* ATS_MODEL_MAX_OUTPUTS -- output_list's own cap, see below */

#define ATS_CFG_STR_MAX 64

/* item 3: the horizon past which an unsubstantiated zone/area value
 * stops being asserted as current. Defined here so the (unbuilt) MQTT
 * `unavailable` publish and /status's `unknown` rendering share one
 * constant and can never disagree about which zones are stale. */
#define ATS_ZONE_STALE_AFTER_S 900

/* Output ("uitgang") control. Superseded 2026-09-02: no
 * longer a fixed 1-16 range -- output_list below is an operator-entered,
 * arbitrary (possibly sparse) list, up to ATS_MODEL_MAX_OUTPUTS entries,
 * decimal or hex ("1,2,17,0x20") in the web UI. Confirmed against all 16
 * outputs on the ATS2001 bench rig (2026-09-01); a later
 * Titan-trace analysis showed real installations using output numbers well
 * past 16 (output 32 confirmed), which is what made the fixed range wrong. */

#define ATS_CFG_DEV_NAME_DEFAULT "ATS Connect"

typedef struct {
    char     wifi_ssid[ATS_CFG_STR_MAX];
    char     wifi_pass[ATS_CFG_STR_MAX];
    /* Lets the operator turn the WiFi radio off entirely on a board with a
     * second interface (ATS_BOARD_HAS_ETHERNET) -- never honoured otherwise:
     * net_manager.c forces this true on any board without one, since that
     * would otherwise be the one setting able to make a device permanently
     * unreachable with no recovery path. Defaults true so every existing
     * device's behaviour is unchanged until an operator on Ethernet
     * deliberately opts out. */
    bool     wifi_enabled;
    /* Ethernet addressing, on ATS_BOARD_HAS_ETHERNET boards only -- ignored
     * (net_manager.c never reads it) on any other board, same as every
     * Ethernet-specific field. `eth_dhcp` true (the default) means DHCP and
     * the four fields below are unused; false means static, and all four
     * are required together (validated as a group in web_settings.c) -- a
     * static IP with no gateway or netmask is not a usable configuration,
     * so there is no partial-static state to represent. `eth_dns` may be
     * left empty even in static mode: an empty resolver is a real, working
     * configuration for a device that only ever uses raw IPs (MQTT to a
     * broker by address, no OTA checks), just not a common one. */
    bool     eth_dhcp;
    char     eth_ip[16];
    char     eth_netmask[16];
    char     eth_gateway[16];
    char     eth_dns[16];
    /* The human-readable label Home Assistant shows as the device name, and
     * what the web pages put in their title and heading. main.c's
     * resolve_identity() appends the device id to this default at boot (in
     * RAM only) so two bridges are distinguishable out of the box -- without
     * that, every unit called itself the same thing in both places. */
    char     dev_name[ATS_CFG_STR_MAX];
    /* DHCP + mDNS name -- "<hostname>.local", default "ats-connect".
     * Separate from dev_name (the human-readable label HA shows) because
     * this one has to be a valid DNS label; see ats_hostname.h. */
    char     hostname[ATS_HOSTNAME_MAX];
    /* RAM-ONLY, never loaded and never saved: true while dev_name/hostname
     * above hold the per-device default resolve_identity() derived at boot
     * rather than something an operator typed.
     *
     * This is what makes "has the operator chosen a name?" answerable, and
     * it has to be a flag rather than a comparison. The old test was
     * `strcmp(dev_name, ATS_CFG_DEV_NAME_DEFAULT) == 0`, which cannot tell a
     * deliberate "ATS Connect" from an unset one -- so naming a device after
     * the product silently reverted on every boot (found 2026-08-27).
     *
     * ats_config_save() writes an EMPTY string for a field whose flag is
     * set, so a default never becomes a stored setting. Storing it is what
     * destroys the distinction: once NVS holds the derived name, "it came
     * from NVS" no longer means "somebody chose it". */
    bool     dev_name_is_default;
    bool     hostname_is_default;
    char     web_pass_hash[65]; /* hex SHA-256(salt || password) + NUL; empty = unset */
    char     web_pass_salt[33]; /* 16 random bytes, hex + NUL; generated once at first password set */

    /* Panel address auto-detect, implemented
     * 2026-08-15 in main.c's app_main() + panel/panel_addr_scan.c.
     * `panel_addr_known` false means "run the scan at next boot" -- the
     * default (first boot, or the portal's address field left blank to
     * force a rescan). A scan that finds nothing falls back to address 1
     * (both test panels) without setting this true, so it retries
     * every boot until either the scan succeeds or the portal's manual
     * override sets an address explicitly. */
    bool     panel_addr_known;
    uint8_t  panel_addr;
    /* Set true only by the scan path (main.c's app_main()), false whenever
     * the settings page saves an explicit address -- the design notes wants the
     * status page to say "1 (auto-detected)" vs "1 (set manually)", which
     * panel_addr_known alone can't distinguish (both paths set it true). */
    bool     panel_addr_auto;
    char     panel_pass[11]; /* 10 ASCII digits + NUL, factory default "0123456789" */

    uint16_t poll_area_s;    /* 0 = off (default) */

    /* Per-area "in use" overrides. Both default 0,
     * meaning "derive from zone membership and trust it". Only DEVIATIONS
     * are stored: an area the operator never touched keeps tracking the
     * panel, so moving a zone into a previously empty area makes that area
     * appear without anyone editing config. bit (n-1) = area n. */
    uint16_t area_force_on;
    uint16_t area_force_off;
    uint16_t poll_zone_s;    /* 0 = off (default) */

    char     lang[8];        /* "nl" or "en" -- required at provisioning */
    bool     clock_sync;

    bool     control_enabled;

    /* Control users -- up to ATS_CONTROL_MAX_USERS (5)
     * independently named PIN codes, each with its own area authorization
     * (control_auth.h's ats_control_user_t). Loaded/saved separately via
     * ats_config_load_control_users()/ats_config_save_control_users() below,
     * same blob-per-slot + schema-version NVS pattern as the notify rules
     * (see app_config.c's ATS_CONTROL_USER_SCHEMA_VERSION) -- NOT part of
     * ats_config_load()/ats_config_save(). A slot with pin_hash[0]=='\0' is
     * unused; all 5 unused = feature off, same as the old single-PIN
     * "unset hash" convention it replaces. */
    ats_control_user_t control_users[ATS_CONTROL_MAX_USERS];
    bool     control_pin_arm; /* GLOBAL, not per-user: false = PIN gates disarm/bypass only, not arm (the default) */

    /* Output ("uitgang") SET/RESET over MQTT. Deliberately
     * INDEPENDENT of control_pin_arm/control_users -- outputs aren't an
     * arm/disarm-class risk, so this is gated by the checkbox alone, no PIN
     * check. */
    bool     control_output_enabled;

    /* Operator-entered output list, 2026-09-02 -- replaces the old fixed
     * 1-16 range (this file's own comment above). Parsed at save time from
     * the web UI's "1,2,17,0x20" (decimal or hex, comma-separated) text into
     * this plain array; `output_list[i]` for `i < output_count` are the only
     * meaningful entries. The SAME list decides both what's pollable
     * (poll_output_s below) and what's switchable (control_output_enabled
     * above still gates whether SET/RESET is accepted at all) -- one list,
     * two uses, matching how the feature was asked for. */
    uint8_t  output_list[ATS_MODEL_MAX_OUTPUTS];
    uint8_t  output_count;

    /* Output status polling (`CMD 0x66`/`0x67`) -- same
     * "0 = seed once, never again" convention as poll_zone_s/poll_area_s
     * below. Independent of control_output_enabled: polling is read-only,
     * so (like zone/area polling) it isn't gated by the write-command
     * checkbox -- only by output_list being non-empty. */
    uint16_t poll_output_s;

    /* Broker address as three fields since 2026-09-13, not one URI string.
     * ats_mqtt_uri_build() (mqtt/mqtt_uri.h) reassembles the URI esp-mqtt
     * wants at connect time. `mqtt_host` empty still means "no broker
     * configured", exactly as an empty mqtt_uri used to.
     *
     * Migration: the legacy NVS key "mqtt_uri" is still READ when
     * "mqtt_host" is absent, and parsed into these three -- see
     * app_config.c's load. It is never written again, so a unit migrates on
     * its first save and the old key is simply left behind. */
    char     mqtt_host[ATS_CFG_STR_MAX];
    uint16_t mqtt_port;
    bool     mqtt_tls;      /* mqtts:// rather than mqtt:// */
    char     mqtt_user[ATS_CFG_STR_MAX];
    char     mqtt_pass[ATS_CFG_STR_MAX];
    char     mqtt_base[ATS_CFG_STR_MAX];
    bool     ha_discovery;
    /* HA discovery topic prefix, default "homeassistant" --
     * a customer with a non-default HA install is otherwise silently
     * invisible to the device, with no error to diagnose. */
    char     ha_prefix[ATS_CFG_STR_MAX];

    /* Titan passthrough mode, the design notes. Off by default;
     * ticking it on the dashboard reboots straight into a transparent
     * TCP<->UART pipe (main/service/passthrough.c) with every normal
     * function -- panel session, MQTT, HA, notifications -- off.
     * Untick + reboot to return to normal (a mode switch, not a live
     * suspend). */
    bool                 passthrough_enabled;

    /* Set when the WiFi credentials are changed from the web UI (or cleared
     * by "forget this network"), cleared by main.c on the next boot after it
     * has shortened the portal fallback. Purpose: the normal 5-minute wait
     * before the AP reopens (ATS_NET_PORTAL_FALLBACK_MS) is right for a boot
     * that fails for unknown reasons, and far too long when someone has just
     * mistyped an SSID and is standing next to the device. One boot at 60 s,
     * then back to normal. */
    bool                 wifi_recheck;
} ats_config_t;

/* Fills `cfg` with the defaults. Does not touch NVS. */
void ats_config_defaults(ats_config_t *cfg);

/* Opens NVS namespace "ats" and loads every key, falling back to the
 * default for any key not yet written (e.g. first boot). Always succeeds
 * from the caller's point of view -- an NVS error for one key just means
 * that key keeps its default. */
void ats_config_load(ats_config_t *cfg);

/* Writes every field of `cfg` to NVS and commits. Returns false on an NVS
 * error (caller should log and retry, not silently drop the change). */
bool ats_config_save(const ats_config_t *cfg);

/* Erases the whole "ats" NVS namespace and reboots -- the boot-button-hold
 * factory reset. Does not return. */
void ats_config_factory_reset(void) __attribute__((noreturn));

/* Notification rules live in the same "ats" NVS namespace, one
 * blob per slot ("rule0".."rule7"), separate from ats_config_t -- app_config
 * owns their NVS I/O only; notify_rules.c owns the in-memory copy and all
 * matching logic (see its own header comment for the full split rationale).
 * On a first-ever boot (no "rule_cnt" key yet), loads the single shipped
 * default rule into slot 0 rather than an empty set. */
void ats_config_load_notify_rules(ats_notify_rule_t rules[ATS_NOTIFY_MAX_RULES], uint8_t *count);
bool ats_config_save_notify_rules(const ats_notify_rule_t rules[ATS_NOTIFY_MAX_RULES], uint8_t count);

/* Control users live in the same "ats" NVS namespace, one blob
 * per slot ("ctlusr0".."ctlusr4"), same split as the notify rules above --
 * app_config owns their NVS I/O only; control_auth.c owns verification. On a
 * schema-version mismatch (including "never written", true for every device
 * flashed before this feature existed), every slot resets to unused -- no
 * attempt to reinterpret the old single control_pin_hash/control_pin_salt
 * keys this replaces, matching the notify-rule precedent's own reasoning. */
void ats_config_load_control_users(ats_control_user_t users[ATS_CONTROL_MAX_USERS]);
bool ats_config_save_control_users(const ats_control_user_t users[ATS_CONTROL_MAX_USERS]);
