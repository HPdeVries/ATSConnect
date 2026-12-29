#include "web_settings.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ats_hostname.h"
#include "board_config.h"
#include "control_auth.h"
#include "mqtt_uri.h"

/* ---- tiny x-www-form-urlencoded helpers -- deliberately a second, small
 * copy of web_api.c's own url_decode()/form_get(), not a shared header:
 * those two functions are trivial, and duplicating them here is what keeps
 * this module free of any web_api.c/ESP-IDF dependency at all (the whole
 * point of splitting it out, see this file's header comment). ---- */

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *in, char *out, size_t out_cap)
{
    size_t oi = 0;
    for (size_t i = 0; in[i] != '\0' && oi + 1 < out_cap; i++) {
        if (in[i] == '+') {
            out[oi++] = ' ';
        } else if (in[i] == '%' && in[i + 1] && in[i + 2]) {
            int hi = hex_nibble(in[i + 1]);
            int lo = hex_nibble(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out[oi++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
            out[oi++] = in[i];
        } else {
            out[oi++] = in[i];
        }
    }
    out[oi] = '\0';
}

static bool form_get(const char *body, const char *key, char *out, size_t out_cap)
{
    size_t key_len = strlen(key);
    const char *p = body;
    while (p != NULL && *p != '\0') {
        const char *eq = strchr(p, '=');
        if (!eq) {
            break;
        }
        const char *amp = strchr(eq, '&');
        size_t field_len = (size_t)(eq - p);
        if (field_len == key_len && strncmp(p, key, key_len) == 0) {
            size_t val_len = amp ? (size_t)(amp - eq - 1) : strlen(eq + 1);
            char raw[300]; /* every settings field is short -- device/panel/mqtt strings, PINs, addresses */
            if (val_len >= sizeof(raw)) {
                val_len = sizeof(raw) - 1;
            }
            memcpy(raw, eq + 1, val_len);
            raw[val_len] = '\0';
            url_decode(raw, out, out_cap);
            return true;
        }
        p = amp ? amp + 1 : NULL;
    }
    out[0] = '\0';
    return false;
}

static bool is_all_digits(const char *s, size_t exact_len)
{
    size_t len = strlen(s);
    if (len != exact_len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (!isdigit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

ats_settings_section_t ats_settings_section_from_str(const char *s)
{
    if (strcmp(s, "panel") == 0) return ATS_SETTINGS_SECT_PANEL;
    if (strcmp(s, "mqtt") == 0) return ATS_SETTINGS_SECT_MQTT;
    if (strcmp(s, "control") == 0) return ATS_SETTINGS_SECT_CONTROL;
    if (strcmp(s, "device") == 0) return ATS_SETTINGS_SECT_DEVICE;
    if (strcmp(s, "wifi") == 0) return ATS_SETTINGS_SECT_WIFI;
    if (strcmp(s, "ethernet") == 0) return ATS_SETTINGS_SECT_ETHERNET;
    return ATS_SETTINGS_SECT_UNKNOWN;
}

const char *ats_settings_section_to_str(ats_settings_section_t sect)
{
    switch (sect) {
    case ATS_SETTINGS_SECT_PANEL:   return "panel";
    case ATS_SETTINGS_SECT_MQTT:    return "mqtt";
    case ATS_SETTINGS_SECT_CONTROL: return "control";
    case ATS_SETTINGS_SECT_DEVICE:  return "device";
    case ATS_SETTINGS_SECT_WIFI:    return "wifi";
    case ATS_SETTINGS_SECT_ETHERNET: return "ethernet";
    case ATS_SETTINGS_SECT_UNKNOWN:
    default:                        return "";
    }
}

bool ats_settings_section_needs_reboot(ats_settings_section_t sect)
{
    /* The PIN and control_pin_arm ARE read live by panel_task on every
     * command -- but control_enabled itself is not:
     * main.c's on_mqtt_connected() only (re)subscribes to the command
     * topics when control_enabled is true, and only does so AT CONNECT
     * TIME -- there is no live re-check anywhere else (see that function's
     * own comment). Flipping control_enabled off while MQTT stays
     * connected leaves the existing subscription in place, so commands
     * keep being processed until either a reboot or an MQTT reconnect
     * forces on_mqtt_connected() to run again; flipping it on has the
     * mirror problem (no subscription until the next reconnect). Since
     * this section's master switch genuinely doesn't apply promptly,
     * ALL four sections need the reboot-pending banner, not three. */
    return sect == ATS_SETTINGS_SECT_PANEL || sect == ATS_SETTINGS_SECT_MQTT ||
           sect == ATS_SETTINGS_SECT_DEVICE || sect == ATS_SETTINGS_SECT_CONTROL ||
           sect == ATS_SETTINGS_SECT_WIFI || sect == ATS_SETTINGS_SECT_ETHERNET;
}

/* Dotted-quad only -- exactly four 0-255 octets separated by single dots, no
 * empty octet (rejects a leading/trailing/doubled dot). Hand-rolled rather
 * than esp_netif_str_to_ip4()/inet_pton(): this file has no ESP-IDF
 * dependency by design (see its own header comment), and this validation is
 * pure syntax, not anything the network stack needs to be involved in. */
static bool is_ipv4(const char *s)
{
    int octets = 0, digits = 0, value = 0;
    for (const char *p = s; ; p++) {
        if (*p >= '0' && *p <= '9') {
            digits++;
            if (digits > 3) {
                return false;
            }
            value = value * 10 + (*p - '0');
            if (value > 255) {
                return false;
            }
        } else if (*p == '.' || *p == '\0') {
            if (digits == 0) {
                return false; /* ".." or a leading/trailing dot */
            }
            octets++;
            digits = 0;
            value = 0;
            if (*p == '\0') {
                return octets == 4;
            }
        } else {
            return false;
        }
    }
}

/* the design's per-area "in use" checkboxes. Stores only the DEVIATIONS from the
 * derivation, so an area the operator never touched keeps tracking the panel:
 * move a zone into a previously empty area and it appears on its own.
 *
 * The derivation is carried in a hidden `area_derived` field rather than read
 * from the model, for two reasons. It keeps this file portable and
 * host-testable with no model dependency -- and, more to the point, it makes
 * the override relative to what the operator actually SAW. If the panel is
 * rediscovered between rendering the form and submitting it, resolving
 * against a newer derivation would silently record a decision they never made.
 *
 * A missing `area_derived` (an old form, a hand-made POST) is treated as 0,
 * which makes every ticked box an explicit force-on and every unticked one a
 * no-op. That is the safe direction: it can add areas, never hide them. */
static void apply_area_use(const char *body, ats_config_t *cfg)
{
    char derived_s[8];
    form_get(body, "area_derived", derived_s, sizeof(derived_s));
    uint16_t derived = (uint16_t)atoi(derived_s);

    uint16_t on = 0, off = 0;
    for (unsigned n = 1; n <= 16; n++) {
        char field[12], val[8];
        snprintf(field, sizeof(field), "area%u", n);
        form_get(body, field, val, sizeof(val));
        bool want = (val[0] != '\0');                       /* checkbox present = ticked */
        bool was  = (derived & (uint16_t)(1u << (n - 1))) != 0;
        if (want == was) {
            continue;                                       /* agrees with the derivation -- no override */
        }
        if (want) {
            on |= (uint16_t)(1u << (n - 1));
        } else {
            off |= (uint16_t)(1u << (n - 1));
        }
    }
    cfg->area_force_on = on;
    cfg->area_force_off = off;
}

static bool apply_panel(const char *body, ats_config_t *cfg, const char **error)
{
    char panel_addr[4], panel_pass[16], poll_zone[8], poll_area[8], lang[8], clock_sync[8];
    form_get(body, "panel_addr", panel_addr, sizeof(panel_addr));
    form_get(body, "panel_pass", panel_pass, sizeof(panel_pass));
    form_get(body, "poll_zone_s", poll_zone, sizeof(poll_zone));
    form_get(body, "poll_area_s", poll_area, sizeof(poll_area));
    form_get(body, "lang", lang, sizeof(lang));
    form_get(body, "clock_sync", clock_sync, sizeof(clock_sync));

    if (panel_addr[0] != '\0' && (strlen(panel_addr) != 1 || panel_addr[0] < '0' || panel_addr[0] > '3')) {
        *error = "Panel address must be 0-3, or blank.";
        return false;
    }
    if (panel_pass[0] != '\0' && !is_all_digits(panel_pass, 10)) {
        *error = "The panel password must be exactly 10 digits.";
        return false;
    }
    if (strcmp(lang, "nl") != 0 && strcmp(lang, "en") != 0) {
        *error = "Choose a language.";
        return false;
    }
    uint32_t pz = (uint32_t)atoi(poll_zone);
    uint32_t pa = (uint32_t)atoi(poll_area);
    if ((pz != 0 && pz < 10) || pz > 0xFFFF || (pa != 0 && pa < 10) || pa > 0xFFFF) {
        *error = "Poll intervals must be 0 (off) or at least 10 seconds.";
        return false;
    }

    /* Every field validated -- now, and only now, mutate cfg. */
    if (panel_addr[0] != '\0') {
        cfg->panel_addr = (uint8_t)(panel_addr[0] - '0');
        cfg->panel_addr_known = true;
        cfg->panel_addr_auto = false; /* an explicit save here is a MANUAL address, not the scan */
    } else {
        cfg->panel_addr_known = false; /* blank = force a rescan at next boot, same as before the split */
    }
    if (panel_pass[0] != '\0') {
        strlcpy(cfg->panel_pass, panel_pass, sizeof(cfg->panel_pass));
    }
    cfg->poll_zone_s = (uint16_t)pz;
    cfg->poll_area_s = (uint16_t)pa;
    strlcpy(cfg->lang, lang, sizeof(cfg->lang));
    cfg->clock_sync = (strcmp(clock_sync, "on") == 0);
    apply_area_use(body, cfg);
    return true;
}

static bool apply_mqtt(const char *body, ats_config_t *cfg, const char **error)
{
    char mqtt_host[ATS_CFG_STR_MAX], mqtt_port[8], mqtt_tls[8];
    char mqtt_user[ATS_CFG_STR_MAX], mqtt_pass[ATS_CFG_STR_MAX], mqtt_base[ATS_CFG_STR_MAX];
    char ha_prefix[ATS_CFG_STR_MAX], ha_discovery[8];
    form_get(body, "mqtt_host", mqtt_host, sizeof(mqtt_host));
    form_get(body, "mqtt_port", mqtt_port, sizeof(mqtt_port));
    form_get(body, "mqtt_tls", mqtt_tls, sizeof(mqtt_tls));
    form_get(body, "mqtt_user", mqtt_user, sizeof(mqtt_user));
    form_get(body, "mqtt_pass", mqtt_pass, sizeof(mqtt_pass));
    form_get(body, "mqtt_base", mqtt_base, sizeof(mqtt_base));
    form_get(body, "ha_prefix", ha_prefix, sizeof(ha_prefix));
    form_get(body, "ha_discovery", ha_discovery, sizeof(ha_discovery));

    bool want_tls = (strcmp(mqtt_tls, "on") == 0);

    /* A host field containing a scheme or a colon is something the user
     * pasted whole ("mqtt://192.168.1.5:1883"), which is exactly what this
     * box replaced and therefore exactly what people will paste into it.
     * Splitting it is friendlier than rejecting it, and it reuses the same
     * parser the NVS migration runs -- one code path, one set of tests. A
     * pasted scheme/port wins over the separate fields, because it is the
     * more specific thing the user just typed. */
    uint16_t parsed_port = 0;
    bool parsed_tls = want_tls;
    if (strstr(mqtt_host, "://") != NULL || strchr(mqtt_host, ':') != NULL) {
        char split_host[ATS_CFG_STR_MAX];
        uint16_t p = 0;
        bool t = want_tls;
        if (ats_mqtt_uri_parse(mqtt_host, split_host, sizeof(split_host), &p, &t)) {
            strlcpy(mqtt_host, split_host, sizeof(mqtt_host));
            parsed_port = p;
            parsed_tls = t;
        }
    }

    uint16_t port_val;
    if (parsed_port != 0) {
        port_val = parsed_port;
    } else if (mqtt_port[0] == '\0') {
        /* Blank port means "the standard one for this scheme", so ticking
         * TLS on a device that has never had a port set does the obvious
         * thing instead of failing validation. */
        port_val = parsed_tls ? ATS_MQTT_PORT_DEFAULT_TLS : ATS_MQTT_PORT_DEFAULT;
    } else {
        char *end = NULL;
        unsigned long v = strtoul(mqtt_port, &end, 10);
        if (end == mqtt_port || *end != '\0' || v == 0 || v > 65535) {
            *error = "Broker port must be a number from 1 to 65535.";
            return false;
        }
        port_val = (uint16_t)v;
    }

    /* Everything above is validated before ANY field is written -- the design's
     * fail-closed rule for this dispatcher: a section either applies whole
     * or not at all. */
    strlcpy(cfg->mqtt_host, mqtt_host, sizeof(cfg->mqtt_host));
    cfg->mqtt_port = port_val;
    cfg->mqtt_tls = parsed_tls;
    strlcpy(cfg->mqtt_user, mqtt_user, sizeof(cfg->mqtt_user));
    if (mqtt_pass[0] != '\0') {
        strlcpy(cfg->mqtt_pass, mqtt_pass, sizeof(cfg->mqtt_pass));
    }
    strlcpy(cfg->mqtt_base, mqtt_base, sizeof(cfg->mqtt_base));
    cfg->ha_discovery = (strcmp(ha_discovery, "on") == 0);
    if (ha_prefix[0] != '\0') {
        strlcpy(cfg->ha_prefix, ha_prefix, sizeof(cfg->ha_prefix));
    }
    return true;
}

/* Parses "1,3,5"-style comma list into a bit mask (bit (n-1) = area n), same
 * shape as web_api.c's notify-rule "Areas (comma-separated, blank = all)"
 * field. Blank -> 0 -> no restriction (mirrors notify_rules.h's own
 * match_areas "empty = no restriction"). Returns false on anything that
 * isn't a comma-separated list of 1-16. */
static bool parse_area_list(const char *s, uint16_t *mask_out, const char **error)
{
    uint16_t mask = 0;
    const char *p = s;
    while (*p != '\0') {
        char *end;
        long a = strtol(p, &end, 10);
        if (end == p || a < 1 || a > 16) {
            *error = "Areas must be numbers 1-16, comma-separated (blank = all).";
            return false;
        }
        mask |= (uint16_t)(1u << (a - 1));
        p = end;
        if (*p == ',') {
            p++;
        } else if (*p != '\0') {
            *error = "Areas must be numbers 1-16, comma-separated (blank = all).";
            return false;
        }
    }
    *mask_out = mask;
    return true;
}

/* Parses "1,2,17,0x20"-style comma list (decimal or hex
 * -- output numbers a genuine capture has shown going well past 16) into
 * `out`/`count_out`. Deliberately NOT `strtol(..., 0)` (base 0): that
 * recognizes a bare "0" PREFIX as octal, so an operator typing "017" for
 * output seventeen would silently get 15 -- only an explicit "0x"/"0X"
 * prefix switches to hex, everything else is base 10. Blank input is valid
 * (an empty list, the default). Rejects anything out of 1-255 (the
 * protocol's OUT field is one byte, and 0 is never a real output number),
 * a duplicate, or more than ATS_MODEL_MAX_OUTPUTS entries. */
static bool parse_output_list(const char *s, uint8_t *out, uint8_t *count_out, const char **error)
{
    static const char *const kMsg = "Outputs must be numbers 1-255 (decimal or 0x hex), comma-separated, "
                                     "at most 32.";
    uint8_t count = 0;
    const char *p = s;
    while (*p != '\0') {
        int base = 10;
        if ((p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))) {
            base = 16;
        }
        char *end;
        long v = strtol(p, &end, base);
        if (end == p || v < 1 || v > 255) {
            *error = kMsg;
            return false;
        }
        for (uint8_t i = 0; i < count; i++) {
            if (out[i] == (uint8_t)v) {
                *error = "Each output may appear only once in the list.";
                return false;
            }
        }
        if (count >= ATS_MODEL_MAX_OUTPUTS) {
            *error = kMsg;
            return false;
        }
        out[count++] = (uint8_t)v;
        p = end;
        if (*p == ',') {
            p++;
        } else if (*p != '\0') {
            *error = kMsg;
            return false;
        }
    }
    *count_out = count;
    return true;
}

static bool apply_control(const char *body, ats_config_t *cfg,
                           ats_settings_secrets_t *secrets, const char **error)
{
    char control_en[8], control_pin_arm[8], control_output_en[8];
    char output_list_val[160], poll_output_val[8];
    form_get(body, "control_en", control_en, sizeof(control_en));
    form_get(body, "control_pin_arm", control_pin_arm, sizeof(control_pin_arm));
    form_get(body, "control_output_en", control_output_en, sizeof(control_output_en));
    form_get(body, "output_list", output_list_val, sizeof(output_list_val));
    form_get(body, "poll_output_s", poll_output_val, sizeof(poll_output_val));

    uint8_t output_list[ATS_MODEL_MAX_OUTPUTS] = {0}; /* zeroed -- entries past output_count must never carry stack garbage into cfg/NVS */
    uint8_t output_count = 0;
    if (!parse_output_list(output_list_val, output_list, &output_count, error)) {
        return false;
    }
    uint32_t poll_output = (uint32_t)atoi(poll_output_val);
    if ((poll_output != 0 && poll_output < 10) || poll_output > 0xFFFF) {
        *error = "The output poll interval must be 0 (off) or at least 10 seconds.";
        return false;
    }

    /* Deliberately larger than ATS_CONTROL_USER_NAME_MAX+1: form_get()
     * truncates silently at out_cap, and a buffer sized to the limit would
     * make an over-length name indistinguishable from one that's exactly
     * 10 characters -- this headroom is what lets the strlen() check below
     * actually catch and reject it instead. */
    char name[ATS_CONTROL_MAX_USERS][32];
    char pin[ATS_CONTROL_MAX_USERS][16];
    bool clear_pin[ATS_CONTROL_MAX_USERS];
    uint16_t area_mask[ATS_CONTROL_MAX_USERS];
    /* Unlike name/pin's "blank VALUE means keep current", areas%u is keyed
     * on FIELD PRESENCE: the real settings page always resubmits every
     * user's current area list (even unchanged, even empty), so an empty
     * value there is a deliberate "no restriction" -- but a field that's
     * entirely ABSENT (an old/hand-crafted partial POST, the case this
     * section's own isolation tests exist to cover) must leave that user's
     * area_mask untouched, exactly like every other section field this
     * request never mentioned. A value-based "blank = keep" rule can't
     * express "clear the restriction back to all areas" at all, which is
     * why areas%u can't just follow name%u's convention. */
    bool areas_present[ATS_CONTROL_MAX_USERS];

    for (unsigned i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
        char field[16], clear_val[8], areas_val[64];

        snprintf(field, sizeof(field), "name%u", i);
        form_get(body, field, name[i], sizeof(name[i]));
        snprintf(field, sizeof(field), "pin%u", i);
        form_get(body, field, pin[i], sizeof(pin[i]));
        snprintf(field, sizeof(field), "pin_clear%u", i);
        form_get(body, field, clear_val, sizeof(clear_val));
        snprintf(field, sizeof(field), "areas%u", i);
        areas_present[i] = form_get(body, field, areas_val, sizeof(areas_val));

        clear_pin[i] = (strcmp(clear_val, "on") == 0);
        if (pin[i][0] != '\0' && clear_pin[i]) {
            *error = "Enter a new PIN or clear it, not both.";
            return false;
        }
        if (pin[i][0] != '\0' && !ats_control_auth_pin_valid(pin[i])) {
            *error = "Each PIN must be 4-8 digits.";
            return false;
        }
        if (strlen(name[i]) > ATS_CONTROL_USER_NAME_MAX) {
            *error = "A user name is at most 10 characters.";
            return false;
        }
        if (areas_present[i] && !parse_area_list(areas_val, &area_mask[i], error)) {
            return false;
        }
    }

    /* Two users sharing one PIN makes "who did it" ambiguous -- the whole
     * point of this feature. Only checked among PINs actually typed in THIS
     * submission (an unchanged slot's PIN never leaves cfg as plaintext, same
     * as web_pass/mqtt_pass), which is the case that's actually preventable
     * here. */
    for (unsigned i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
        if (pin[i][0] == '\0') {
            continue;
        }
        for (unsigned j = i + 1; j < ATS_CONTROL_MAX_USERS; j++) {
            if (pin[j][0] != '\0' && strcmp(pin[i], pin[j]) == 0) {
                *error = "Two users can't share the same PIN.";
                return false;
            }
        }
    }

    /* Every field validated -- now, and only now, mutate cfg/secrets. */
    cfg->control_enabled = (strcmp(control_en, "on") == 0);
    cfg->control_pin_arm = (strcmp(control_pin_arm, "on") == 0);
    cfg->control_output_enabled = (strcmp(control_output_en, "on") == 0);
    memcpy(cfg->output_list, output_list, sizeof(cfg->output_list));
    cfg->output_count = output_count;
    cfg->poll_output_s = (uint16_t)poll_output;
    for (unsigned i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
        if (name[i][0] != '\0') {
            strlcpy(cfg->control_users[i].name, name[i], sizeof(cfg->control_users[i].name));
        }
        if (areas_present[i]) {
            cfg->control_users[i].area_mask = area_mask[i];
        }
        secrets->control_pin_clear[i] = clear_pin[i];
        if (!clear_pin[i] && pin[i][0] != '\0') {
            strlcpy(secrets->control_pin[i], pin[i], sizeof(secrets->control_pin[i]));
        }
    }
    return true;
}

static bool apply_device(const char *body, ats_config_t *cfg,
                          ats_settings_secrets_t *secrets, const char **error)
{
    char dev_name[ATS_CFG_STR_MAX], hostname[ATS_HOSTNAME_MAX], web_pass[ATS_CFG_STR_MAX];
    form_get(body, "dev_name", dev_name, sizeof(dev_name));
    form_get(body, "hostname", hostname, sizeof(hostname));
    form_get(body, "web_pass", web_pass, sizeof(web_pass));

    char clean_hostname[ATS_HOSTNAME_MAX] = "";
    if (hostname[0] != '\0') {
        if (ats_hostname_sanitize(hostname, clean_hostname, sizeof(clean_hostname)) == 0) {
            *error = "The network name needs at least one letter or digit.";
            return false;
        }
    }
    if (web_pass[0] != '\0' && strlen(web_pass) < 4) {
        *error = "The web UI password must be at least 4 characters.";
        return false;
    }

    /* Clearing the flag is what turns this from a derived default into a
     * chosen setting, and it is the ONLY thing that does: ats_config_save()
     * writes an empty string for a field still marked default, so without
     * this the typed name would never reach NVS. It also means a name equal
     * to the product's own -- "ATS Connect" -- is now kept, which the old
     * strcmp in resolve_identity() could not do. */
    if (dev_name[0] != '\0') {
        strlcpy(cfg->dev_name, dev_name, sizeof(cfg->dev_name));
        cfg->dev_name_is_default = false;
    }
    if (clean_hostname[0] != '\0') {
        strlcpy(cfg->hostname, clean_hostname, sizeof(cfg->hostname));
        cfg->hostname_is_default = false;
    }
    if (web_pass[0] != '\0') {
        strlcpy(secrets->web_pass, web_pass, sizeof(secrets->web_pass));
    }
    return true;
}

/* New WiFi credentials never take effect live -- app_config.h's own rule and
 * net_manager.h's: no ordering of esp_wifi_set_mode()/set_config() works on a
 * started driver (it crashed twice on real hardware 2026-08-14), so this only
 * writes cfg and the caller reboots. See the header for the blank-password
 * rule, which is the part that is easy to get wrong. */
static bool apply_wifi(const char *body, ats_config_t *cfg, const char **error)
{
    char ssid[ATS_CFG_STR_MAX], pass[ATS_CFG_STR_MAX];
    form_get(body, "wifi_ssid", ssid, sizeof(ssid));
    form_get(body, "wifi_pass", pass, sizeof(pass));

    if (ssid[0] == '\0') {
        *error = "A WiFi network name is required. To clear WiFi entirely, "
                 "use \"Forget this network\" instead.";
        return false;
    }

    bool ssid_changed = (strcmp(ssid, cfg->wifi_ssid) != 0);
    bool pass_changed;
    if (pass[0] != '\0') {
        pass_changed = (strcmp(pass, cfg->wifi_pass) != 0);
        strlcpy(cfg->wifi_pass, pass, sizeof(cfg->wifi_pass));
    } else if (ssid_changed) {
        /* A different network with no password given: treat it as open,
         * rather than carrying a credential that cannot belong to it. */
        pass_changed = (cfg->wifi_pass[0] != '\0');
        cfg->wifi_pass[0] = '\0';
    } else {
        pass_changed = false; /* same network, no password typed -- keep it */
    }
    strlcpy(cfg->wifi_ssid, ssid, sizeof(cfg->wifi_ssid));

    /* Only arm the shortened portal fallback when something actually
     * changed: an untouched save must not turn the next boot into a
     * one-minute wait for a network that was never in question. */
    if (ssid_changed || pass_changed) {
        cfg->wifi_recheck = true;
    }

#ifdef ATS_BOARD_HAS_ETHERNET
    /* Only a board with a second interface may turn WiFi off at all --
     * net_manager.h's own safety note. The checkbox only exists in the form
     * on such a board (web_api.c), so this is never reached with a form that
     * doesn't have it. */
    char wifi_enabled[8];
    form_get(body, "wifi_enabled", wifi_enabled, sizeof(wifi_enabled));
    cfg->wifi_enabled = (strcmp(wifi_enabled, "on") == 0);
#else
    /* No second interface on this board -- never selectable, and never read
     * from the form even if something forged the field. net_manager.c
     * enforces this too, as the last line of defence; this is the first. */
    cfg->wifi_enabled = true;
#endif

    return true;
}

/* Ethernet addressing -- dead config on a board without
 * ATS_BOARD_HAS_ETHERNET (net_manager.c never reads it there), but applied
 * the same way regardless of board: unlike wifi_enabled, a wrong static IP
 * here cannot strand the device with literally no way in (WiFi, if still
 * enabled, is unaffected by this section, and every existing recovery path
 * -- the AP portal, the BOOT-button factory reset -- is untouched), so this
 * section doesn't need the same three-layer enforcement. New settings never
 * take effect live, same as WiFi's -- only at the next boot. */
static bool apply_ethernet(const char *body, ats_config_t *cfg, const char **error)
{
    char dhcp[8], ip[16], netmask[16], gateway[16], dns[16];
    form_get(body, "eth_dhcp", dhcp, sizeof(dhcp));
    form_get(body, "eth_ip", ip, sizeof(ip));
    form_get(body, "eth_netmask", netmask, sizeof(netmask));
    form_get(body, "eth_gateway", gateway, sizeof(gateway));
    form_get(body, "eth_dns", dns, sizeof(dns));

    bool use_dhcp = (strcmp(dhcp, "on") == 0);
    if (!use_dhcp) {
        /* IP, netmask and gateway are required together -- a static address
         * with no gateway or no netmask is not a configuration that can
         * actually route anywhere, so there is no useful "partially static"
         * state to allow. DNS may be left blank (the field comment in
         * app_config.h explains why that's still a real, working choice). */
        if (ip[0] == '\0' || netmask[0] == '\0' || gateway[0] == '\0') {
            *error = "A static IP needs an address, netmask and gateway all set.";
            return false;
        }
        if (!is_ipv4(ip) || !is_ipv4(netmask) || !is_ipv4(gateway)) {
            *error = "IP address, netmask and gateway must each be a plain dotted IPv4 address.";
            return false;
        }
        if (dns[0] != '\0' && !is_ipv4(dns)) {
            *error = "DNS server must be a plain dotted IPv4 address, or left blank.";
            return false;
        }
    }

    /* Every field validated -- now, and only now, mutate cfg. Switching TO
     * DHCP deliberately leaves the static fields untouched instead of
     * clearing them: the page may render them disabled while DHCP is
     * selected, and a disabled `<input>` is never submitted at all, so
     * treating an empty post here as "clear it" would silently wipe a
     * static config the moment someone tries DHCP and switches back. */
    cfg->eth_dhcp = use_dhcp;
    if (!use_dhcp) {
        strlcpy(cfg->eth_ip, ip, sizeof(cfg->eth_ip));
        strlcpy(cfg->eth_netmask, netmask, sizeof(cfg->eth_netmask));
        strlcpy(cfg->eth_gateway, gateway, sizeof(cfg->eth_gateway));
        strlcpy(cfg->eth_dns, dns, sizeof(cfg->eth_dns));
    }
    return true;
}

bool ats_settings_apply_section(ats_settings_section_t sect, const char *body,
                                 ats_config_t *cfg, ats_settings_secrets_t *secrets,
                                 const char **error)
{
    memset(secrets, 0, sizeof(*secrets));
    switch (sect) {
    case ATS_SETTINGS_SECT_PANEL:
        return apply_panel(body, cfg, error);
    case ATS_SETTINGS_SECT_MQTT:
        return apply_mqtt(body, cfg, error);
    case ATS_SETTINGS_SECT_CONTROL:
        return apply_control(body, cfg, secrets, error);
    case ATS_SETTINGS_SECT_DEVICE:
        return apply_device(body, cfg, secrets, error);
    case ATS_SETTINGS_SECT_WIFI:
        return apply_wifi(body, cfg, error);
    case ATS_SETTINGS_SECT_ETHERNET:
        return apply_ethernet(body, cfg, error);
    case ATS_SETTINGS_SECT_UNKNOWN:
    default:
        *error = "Unknown settings section -- nothing was changed.";
        return false;
    }
}
