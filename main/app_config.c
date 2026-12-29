#include "app_config.h"

#include "mqtt/mqtt_uri.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "app_config";
static const char *NVS_NS = "ats";

void ats_config_defaults(ats_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));

    /* BOTH names are deliberately left empty (the memset above), and neither
     * is ATS_CFG_DEV_NAME_DEFAULT / ATS_HOSTNAME_DEFAULT: empty means "derive
     * it from this device's id", which main.c's resolve_identity() does at
     * boot. Storing a fleet-wide constant is what made two bridges on one
     * network collide, and pre-filling dev_name here is what would make a
     * first boot indistinguishable from an operator who typed the product
     * name -- the flags below are only trustworthy while empty is the one
     * and only "not chosen" representation. */
    cfg->dev_name_is_default = true;
    cfg->hostname_is_default = true;

    cfg->wifi_enabled = true;
    cfg->eth_dhcp = true; /* eth_ip/netmask/gateway/dns left empty by the memset -- unused while DHCP */

    cfg->panel_addr_known = false;
    cfg->panel_addr = 0;
    strlcpy(cfg->panel_pass, "0123456789", sizeof(cfg->panel_pass));

    cfg->poll_area_s = 0;
    cfg->area_force_on = 0;   /* 0/0 = derive from zone membership */
    cfg->area_force_off = 0;
    cfg->poll_zone_s = 0;

    /* lang has no safe default (getting it wrong renders
     * confidently wrong names) -- left empty, provisioning must set it. */

    cfg->mqtt_port = ATS_MQTT_PORT_DEFAULT;  /* mqtt_host stays empty = not configured */

    cfg->clock_sync = true;
    cfg->control_enabled = false;
    cfg->control_pin_arm = false; /* control_users left all-empty by the memset above -- no users, feature off */
    cfg->control_output_enabled = false;
    cfg->output_count = 0;    /* empty list -- memset already zeroed output_list itself */
    cfg->poll_output_s = 0;

    strlcpy(cfg->mqtt_base, "atsc", sizeof(cfg->mqtt_base));
    cfg->ha_discovery = true;
    strlcpy(cfg->ha_prefix, "homeassistant", sizeof(cfg->ha_prefix));


    cfg->passthrough_enabled = false;
}

static void load_str(nvs_handle_t h, const char *key, char *out, size_t out_cap)
{
    size_t len = out_cap;
    esp_err_t err = nvs_get_str(h, key, out, &len);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "nvs_get_str(%s) failed: %s", key, esp_err_to_name(err));
    }
    /* ESP_ERR_NVS_NOT_FOUND: leave `out` as the caller's default. */
}

static void load_u8(nvs_handle_t h, const char *key, uint8_t *out)
{
    esp_err_t err = nvs_get_u8(h, key, out);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "nvs_get_u8(%s) failed: %s", key, esp_err_to_name(err));
    }
}

static void load_u16(nvs_handle_t h, const char *key, uint16_t *out)
{
    esp_err_t err = nvs_get_u16(h, key, out);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "nvs_get_u16(%s) failed: %s", key, esp_err_to_name(err));
    }
}

static void load_bool(nvs_handle_t h, const char *key, bool *out)
{
    uint8_t v = *out ? 1 : 0;
    esp_err_t err = nvs_get_u8(h, key, &v);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "nvs_get_u8(%s) failed: %s", key, esp_err_to_name(err));
    } else if (err == ESP_OK) {
        *out = (v != 0);
    }
}

void ats_config_load(ats_config_t *cfg)
{
    ats_config_defaults(cfg);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        /* Namespace not created yet (first boot) -- defaults stand. */
        ESP_LOGI(TAG, "no stored config yet (%s), using defaults", esp_err_to_name(err));
        return;
    }

    load_str(h, "wifi_ssid", cfg->wifi_ssid, sizeof(cfg->wifi_ssid));
    load_str(h, "wifi_pass", cfg->wifi_pass, sizeof(cfg->wifi_pass));
    load_bool(h, "wifi_en", &cfg->wifi_enabled);
    load_bool(h, "eth_dhcp", &cfg->eth_dhcp);
    load_str(h, "eth_ip", cfg->eth_ip, sizeof(cfg->eth_ip));
    load_str(h, "eth_mask", cfg->eth_netmask, sizeof(cfg->eth_netmask));
    load_str(h, "eth_gw", cfg->eth_gateway, sizeof(cfg->eth_gateway));
    load_str(h, "eth_dns", cfg->eth_dns, sizeof(cfg->eth_dns));
    /* A stored non-empty value can only have come from an operator now that
     * save() refuses to write defaults -- so this, and nothing else, is the
     * "somebody chose it" signal. */
    load_str(h, "dev_name", cfg->dev_name, sizeof(cfg->dev_name));
    load_str(h, "hostname", cfg->hostname, sizeof(cfg->hostname));
    cfg->dev_name_is_default = (cfg->dev_name[0] == '\0');
    cfg->hostname_is_default = (cfg->hostname[0] == '\0');
    load_str(h, "web_pass", cfg->web_pass_hash, sizeof(cfg->web_pass_hash));
    load_str(h, "web_salt", cfg->web_pass_salt, sizeof(cfg->web_pass_salt));

    load_bool(h, "panel_addr_ok", &cfg->panel_addr_known);
    load_u8(h, "panel_addr", &cfg->panel_addr);
    load_bool(h, "panel_addr_auto", &cfg->panel_addr_auto);
    load_str(h, "panel_pass", cfg->panel_pass, sizeof(cfg->panel_pass));

    load_u16(h, "poll_area_s", &cfg->poll_area_s);
    load_u16(h, "area_on", &cfg->area_force_on);
    load_u16(h, "area_off", &cfg->area_force_off);
    load_u16(h, "poll_zone_s", &cfg->poll_zone_s);

    load_str(h, "lang", cfg->lang, sizeof(cfg->lang));
    load_bool(h, "clock_sync", &cfg->clock_sync);
    load_bool(h, "wifi_recheck", &cfg->wifi_recheck);

    load_bool(h, "control_en", &cfg->control_enabled);
    load_bool(h, "ctl_pin_arm", &cfg->control_pin_arm);
    load_bool(h, "ctl_out_en", &cfg->control_output_enabled);
    load_u8(h, "output_cnt", &cfg->output_count);
    if (cfg->output_count > ATS_MODEL_MAX_OUTPUTS) {
        cfg->output_count = 0; /* corrupt/foreign value -- fail closed to an empty list, never an OOB read below */
    }
    {
        size_t len = sizeof(cfg->output_list);
        nvs_get_blob(h, "output_list", cfg->output_list, &len); /* missing key -- output_list stays all-zero from the caller's memset */
    }
    load_u16(h, "poll_output_s", &cfg->poll_output_s);
    /* control_users (the 5 named PIN slots) load separately via
     * ats_config_load_control_users() -- main.c calls both at boot, same as
     * it already does for notify rules. "ctl_pin_hash"/"ctl_pin_salt" (the
     * single PIN this replaced) are intentionally not read here or anywhere
     * else -- see ats_config_load_control_users()'s own comment. */

    load_str(h, "mqtt_host", cfg->mqtt_host, sizeof(cfg->mqtt_host));
    load_u16(h, "mqtt_port", &cfg->mqtt_port);
    load_bool(h, "mqtt_tls", &cfg->mqtt_tls);
    if (cfg->mqtt_host[0] == '\0') {
        /* Migration from the pre-2026-09-13 single "Broker URI" field. Only
         * when mqtt_host is absent, so it runs once: the first save writes
         * the three new keys and this branch never fires again. The legacy
         * key is deliberately NOT deleted -- leaving it costs 64 bytes of
         * NVS and means a downgrade to older firmware still finds its
         * broker, which matters because OTA rollback is a supported path
         * here (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE). */
        char legacy[ATS_CFG_STR_MAX] = {0};
        load_str(h, "mqtt_uri", legacy, sizeof(legacy));
        if (legacy[0] != '\0') {
            uint16_t port = cfg->mqtt_port;
            bool tls = cfg->mqtt_tls;
            if (ats_mqtt_uri_parse(legacy, cfg->mqtt_host, sizeof(cfg->mqtt_host), &port, &tls)) {
                cfg->mqtt_port = port;
                cfg->mqtt_tls = tls;
            }
        }
    }
    if (cfg->mqtt_port == 0) {
        /* A stored 0 would build no URI at all and read as "not configured"
         * even with a host set -- can only come from a corrupted or
         * hand-edited NVS, but the recovery is free. */
        cfg->mqtt_port = cfg->mqtt_tls ? ATS_MQTT_PORT_DEFAULT_TLS : ATS_MQTT_PORT_DEFAULT;
    }
    load_str(h, "mqtt_user", cfg->mqtt_user, sizeof(cfg->mqtt_user));
    load_str(h, "mqtt_pass", cfg->mqtt_pass, sizeof(cfg->mqtt_pass));
    load_str(h, "mqtt_base", cfg->mqtt_base, sizeof(cfg->mqtt_base));
    load_bool(h, "ha_discovery", &cfg->ha_discovery);
    load_str(h, "ha_prefix", cfg->ha_prefix, sizeof(cfg->ha_prefix));

    load_bool(h, "passthru_en", &cfg->passthrough_enabled);

    nvs_close(h);
}

static bool save_str(nvs_handle_t h, const char *key, const char *val)
{
    esp_err_t err = nvs_set_str(h, key, val);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_set_str(%s) failed: %s", key, esp_err_to_name(err));
        return false;
    }
    return true;
}

bool ats_config_save(const ats_config_t *cfg)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open(rw) failed: %s", esp_err_to_name(err));
        return false;
    }

    bool ok = true;
    ok &= save_str(h, "wifi_ssid", cfg->wifi_ssid);
    ok &= save_str(h, "wifi_pass", cfg->wifi_pass);
    ok &= (nvs_set_u8(h, "wifi_en", cfg->wifi_enabled ? 1 : 0) == ESP_OK);
    ok &= (nvs_set_u8(h, "eth_dhcp", cfg->eth_dhcp ? 1 : 0) == ESP_OK);
    ok &= save_str(h, "eth_ip", cfg->eth_ip);
    ok &= save_str(h, "eth_mask", cfg->eth_netmask);
    ok &= save_str(h, "eth_gw", cfg->eth_gateway);
    ok &= save_str(h, "eth_dns", cfg->eth_dns);
    /* A per-device default is RAM-only and must not become a stored setting:
     * writing it back makes "has the operator chosen a name?" unanswerable
     * for good, which is exactly the bug that let a deliberate "ATS Connect"
     * revert on every boot. Empty is how NVS says "not chosen", and it is
     * what resolve_identity() reads on the next boot. */
    ok &= save_str(h, "dev_name", cfg->dev_name_is_default ? "" : cfg->dev_name);
    ok &= save_str(h, "hostname", cfg->hostname_is_default ? "" : cfg->hostname);
    ok &= save_str(h, "web_pass", cfg->web_pass_hash);
    ok &= save_str(h, "web_salt", cfg->web_pass_salt);

    ok &= (nvs_set_u8(h, "panel_addr_ok", cfg->panel_addr_known ? 1 : 0) == ESP_OK);
    ok &= (nvs_set_u8(h, "panel_addr", cfg->panel_addr) == ESP_OK);
    ok &= (nvs_set_u8(h, "panel_addr_auto", cfg->panel_addr_auto ? 1 : 0) == ESP_OK);
    ok &= save_str(h, "panel_pass", cfg->panel_pass);

    ok &= (nvs_set_u16(h, "poll_area_s", cfg->poll_area_s) == ESP_OK);
    ok &= (nvs_set_u16(h, "area_on", cfg->area_force_on) == ESP_OK);
    ok &= (nvs_set_u16(h, "area_off", cfg->area_force_off) == ESP_OK);
    ok &= (nvs_set_u16(h, "poll_zone_s", cfg->poll_zone_s) == ESP_OK);

    ok &= save_str(h, "lang", cfg->lang);
    ok &= (nvs_set_u8(h, "clock_sync", cfg->clock_sync ? 1 : 0) == ESP_OK);
    ok &= (nvs_set_u8(h, "wifi_recheck", cfg->wifi_recheck ? 1 : 0) == ESP_OK);

    ok &= (nvs_set_u8(h, "control_en", cfg->control_enabled ? 1 : 0) == ESP_OK);
    ok &= (nvs_set_u8(h, "ctl_pin_arm", cfg->control_pin_arm ? 1 : 0) == ESP_OK);
    ok &= (nvs_set_u8(h, "ctl_out_en", cfg->control_output_enabled ? 1 : 0) == ESP_OK);
    ok &= (nvs_set_u8(h, "output_cnt", cfg->output_count) == ESP_OK);
    ok &= (nvs_set_blob(h, "output_list", cfg->output_list, sizeof(cfg->output_list)) == ESP_OK);
    ok &= (nvs_set_u16(h, "poll_output_s", cfg->poll_output_s) == ESP_OK);
    /* control_users saves separately via ats_config_save_control_users() --
     * see ats_config_load_control_users()'s comment. */

    ok &= save_str(h, "mqtt_host", cfg->mqtt_host);
    ok &= (nvs_set_u16(h, "mqtt_port", cfg->mqtt_port) == ESP_OK);
    ok &= (nvs_set_u8(h, "mqtt_tls", cfg->mqtt_tls ? 1 : 0) == ESP_OK);
    ok &= save_str(h, "mqtt_user", cfg->mqtt_user);
    ok &= save_str(h, "mqtt_pass", cfg->mqtt_pass);
    ok &= save_str(h, "mqtt_base", cfg->mqtt_base);
    ok &= (nvs_set_u8(h, "ha_discovery", cfg->ha_discovery ? 1 : 0) == ESP_OK);
    ok &= save_str(h, "ha_prefix", cfg->ha_prefix);

    ok &= (nvs_set_u8(h, "passthru_en", cfg->passthrough_enabled ? 1 : 0) == ESP_OK);

    if (ok) {
        esp_err_t commit_err = nvs_commit(h);
        if (commit_err != ESP_OK) {
            ESP_LOGE(TAG, "nvs_commit failed: %s", esp_err_to_name(commit_err));
            ok = false;
        }
    }

    nvs_close(h);
    return ok;
}

void ats_config_factory_reset(void)
{
    ESP_LOGW(TAG, "factory reset requested (boot button held) -- erasing \"%s\" and rebooting", NVS_NS);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    esp_restart();
}

/* Bump whenever ats_notify_rule_t's layout changes AT ALL -- add, remove,
 * resize, or reorder any field. See notify_rules.h's own NVS PERSISTENCE
 * RULE comment for the full reasoning: a version mismatch is what turns an
 * old, differently-shaped blob into a clean, logged reset to defaults
 * instead of a silent byte-misaligned misread. History: 1 = the original
 * shape; 2 = auth_user/auth_pass grown from 32 to 48 bytes (2026-08-14, to
 * fit a Twilio Account SID/Auth Token) -- the first change made under this
 * scheme, retired the previous append-only-only workaround. */
#define ATS_NOTIFY_RULE_SCHEMA_VERSION 2

void ats_config_load_notify_rules(ats_notify_rule_t rules[ATS_NOTIFY_MAX_RULES], uint8_t *count)
{
    uint8_t cnt = 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t stored_ver = 0;
        /* Missing key (any device flashed before this scheme existed) reads
         * as version 0, which never matches -- correctly forces a reset
         * rather than assuming compatibility it can't verify. */
        nvs_get_u8(h, "rule_ver", &stored_ver);
        bool version_ok = (stored_ver == ATS_NOTIFY_RULE_SCHEMA_VERSION);
        if (!version_ok) {
            ESP_LOGW(TAG, "notify rule schema v%u on disk != current v%u -- resetting all rules to defaults",
                     (unsigned)stored_ver, (unsigned)ATS_NOTIFY_RULE_SCHEMA_VERSION);
        }

        if (nvs_get_u8(h, "rule_cnt", &cnt) != ESP_OK) {
            cnt = 0;
        }
        if (cnt > ATS_NOTIFY_MAX_RULES) {
            cnt = ATS_NOTIFY_MAX_RULES;
        }
        for (uint8_t i = 0; i < cnt; i++) {
            memset(&rules[i], 0, sizeof(rules[i]));
            if (!version_ok) {
                ats_notify_rule_defaults(&rules[i]);
                continue;
            }
            char key[8];
            snprintf(key, sizeof(key), "rule%u", (unsigned)i);
            size_t len = sizeof(rules[i]);
            esp_err_t err = nvs_get_blob(h, key, &rules[i], &len);
            /* Same version -> the blob must be exactly this size; anything
             * else really is missing/corrupt, not just an older layout
             * (the version check above already handles that case). */
            if (err != ESP_OK || len != sizeof(rules[i])) {
                ESP_LOGW(TAG, "notify rule %u missing/corrupt (%s) -- using defaults", (unsigned)i,
                         esp_err_to_name(err));
                ats_notify_rule_defaults(&rules[i]);
            }
        }
        nvs_close(h);
    }
    /* cnt == 0 is a valid state: a new device ships with no rules. */
    *count = cnt;
}

bool ats_config_save_notify_rules(const ats_notify_rule_t rules[ATS_NOTIFY_MAX_RULES], uint8_t count)
{
    if (count > ATS_NOTIFY_MAX_RULES) {
        count = ATS_NOTIFY_MAX_RULES;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open(rw) failed for notify rules: %s", esp_err_to_name(err));
        return false;
    }

    bool ok = (nvs_set_u8(h, "rule_cnt", count) == ESP_OK);
    ok &= (nvs_set_u8(h, "rule_ver", ATS_NOTIFY_RULE_SCHEMA_VERSION) == ESP_OK);
    for (uint8_t i = 0; i < count; i++) {
        char key[8];
        snprintf(key, sizeof(key), "rule%u", (unsigned)i);
        ok &= (nvs_set_blob(h, key, &rules[i], sizeof(rules[i])) == ESP_OK);
    }

    if (ok) {
        esp_err_t commit_err = nvs_commit(h);
        if (commit_err != ESP_OK) {
            ESP_LOGE(TAG, "nvs_commit failed for notify rules: %s", esp_err_to_name(commit_err));
            ok = false;
        }
    }

    nvs_close(h);
    return ok;
}

/* Bump whenever ats_control_user_t's layout changes AT ALL -- add, remove,
 * resize, or reorder any field. Same reasoning as
 * ATS_NOTIFY_RULE_SCHEMA_VERSION above: a version mismatch is what turns an
 * old, differently-shaped blob into a clean, logged reset to "no users
 * configured" instead of a silent byte-misaligned misread. History: 1 = the
 * original 5-slot shape, replacing the single control_pin_hash/
 * control_pin_salt/dev_name-adjacent fields that used to live directly in
 * ats_config_t -- deliberately NOT migrated (see this function's own
 * comment). */
#define ATS_CONTROL_USER_SCHEMA_VERSION 1

void ats_config_load_control_users(ats_control_user_t users[ATS_CONTROL_MAX_USERS])
{
    memset(users, 0, ATS_CONTROL_MAX_USERS * sizeof(users[0]));

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return; /* first boot -- all slots stay unused */
    }

    uint8_t stored_ver = 0;
    /* Missing key -- every device flashed before this feature existed,
     * including one carrying the OLD single control_pin_hash/
     * control_pin_salt keys -- reads as version 0, which never matches.
     * Deliberately no attempt to reinterpret those old keys under the new
     * 5-slot layout (same call the notify-rule schema-version scheme
     * already made): they are simply never read again from here on. */
    nvs_get_u8(h, "ctlusr_ver", &stored_ver);
    if (stored_ver != ATS_CONTROL_USER_SCHEMA_VERSION) {
        ESP_LOGW(TAG, "control user schema v%u on disk != current v%u -- resetting all users to unconfigured",
                 (unsigned)stored_ver, (unsigned)ATS_CONTROL_USER_SCHEMA_VERSION);
        nvs_close(h);
        return;
    }

    for (unsigned i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
        char key[8];
        snprintf(key, sizeof(key), "ctlusr%u", i);
        size_t len = sizeof(users[i]);
        esp_err_t err = nvs_get_blob(h, key, &users[i], &len);
        if (err != ESP_OK || len != sizeof(users[i])) {
            memset(&users[i], 0, sizeof(users[i])); /* missing/corrupt slot -- stays unused */
        }
    }
    nvs_close(h);
}

bool ats_config_save_control_users(const ats_control_user_t users[ATS_CONTROL_MAX_USERS])
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open(rw) failed for control users: %s", esp_err_to_name(err));
        return false;
    }

    bool ok = (nvs_set_u8(h, "ctlusr_ver", ATS_CONTROL_USER_SCHEMA_VERSION) == ESP_OK);
    for (unsigned i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
        char key[8];
        snprintf(key, sizeof(key), "ctlusr%u", i);
        ok &= (nvs_set_blob(h, key, &users[i], sizeof(users[i])) == ESP_OK);
    }

    if (ok) {
        esp_err_t commit_err = nvs_commit(h);
        if (commit_err != ESP_OK) {
            ESP_LOGE(TAG, "nvs_commit failed for control users: %s", esp_err_to_name(commit_err));
            ok = false;
        }
    }

    nvs_close(h);
    return ok;
}
