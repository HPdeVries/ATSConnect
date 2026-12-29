/* Host test for web/web_settings.c:
 * "test/host/test_web_sections.c ... assert that a mqtt POST carrying
 * only MQTT fields leaves poll_zone_s, clock_sync, control_enabled and
 * panel_addr_known at their prior values." This is the regression guard for
 * the whole split -- see the design's table of exactly what a naive split
 * would wipe. */

#include "web_settings.h"

#include <stdio.h>
#include <string.h>

#include "test_util.h"

static ats_config_t distinctive_cfg(void)
{
    ats_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strlcpy(cfg.dev_name, "Example House", sizeof(cfg.dev_name));
    strlcpy(cfg.hostname, "ats-connect", sizeof(cfg.hostname));
    cfg.panel_addr_known = true;
    cfg.panel_addr = 1;
    cfg.panel_addr_auto = true;
    strlcpy(cfg.panel_pass, "0123456789", sizeof(cfg.panel_pass));
    cfg.poll_zone_s = 30;
    cfg.poll_area_s = 60;
    strlcpy(cfg.lang, "nl", sizeof(cfg.lang));
    cfg.clock_sync = true;
    cfg.control_enabled = true;
    strlcpy(cfg.control_users[0].name, "Alice", sizeof(cfg.control_users[0].name));
    strlcpy(cfg.control_users[0].pin_hash, "deadbeef", sizeof(cfg.control_users[0].pin_hash));
    strlcpy(cfg.control_users[0].pin_salt, "cafef00d", sizeof(cfg.control_users[0].pin_salt));
    cfg.control_users[0].area_mask = 0x0003;
    cfg.control_pin_arm = true;
    strlcpy(cfg.mqtt_host, "old-broker", sizeof(cfg.mqtt_host));
    cfg.mqtt_port = 1883;
    cfg.mqtt_tls = false;
    strlcpy(cfg.mqtt_user, "olduser", sizeof(cfg.mqtt_user));
    strlcpy(cfg.mqtt_pass, "oldpass", sizeof(cfg.mqtt_pass));
    strlcpy(cfg.mqtt_base, "atsc", sizeof(cfg.mqtt_base));
    cfg.ha_discovery = true;
    strlcpy(cfg.ha_prefix, "myha", sizeof(cfg.ha_prefix));
    strlcpy(cfg.wifi_ssid, "OldNetwork", sizeof(cfg.wifi_ssid));
    strlcpy(cfg.wifi_pass, "oldwifipass", sizeof(cfg.wifi_pass));
    cfg.wifi_enabled = true;
    cfg.eth_dhcp = false;
    strlcpy(cfg.eth_ip, "192.168.1.50", sizeof(cfg.eth_ip));
    strlcpy(cfg.eth_netmask, "255.255.255.0", sizeof(cfg.eth_netmask));
    strlcpy(cfg.eth_gateway, "192.168.1.1", sizeof(cfg.eth_gateway));
    strlcpy(cfg.eth_dns, "192.168.1.1", sizeof(cfg.eth_dns));
    return cfg;
}

/* The panel-section fields, checked against `before` -- used by every test
 * EXCEPT the one that deliberately saves the panel section itself. */
static void expect_panel_untouched(const ats_config_t *before, const ats_config_t *after)
{
    EXPECT(before->panel_addr_known == after->panel_addr_known);
    EXPECT(before->panel_addr == after->panel_addr);
    EXPECT(before->panel_addr_auto == after->panel_addr_auto);
    EXPECT(strcmp(before->panel_pass, after->panel_pass) == 0);
    EXPECT(before->poll_zone_s == after->poll_zone_s);
    EXPECT(before->poll_area_s == after->poll_area_s);
    EXPECT(strcmp(before->lang, after->lang) == 0);
    EXPECT(before->clock_sync == after->clock_sync);
}

static void expect_mqtt_untouched(const ats_config_t *before, const ats_config_t *after)
{
    EXPECT(strcmp(before->mqtt_host, after->mqtt_host) == 0);
    EXPECT(before->mqtt_port == after->mqtt_port);
    EXPECT(before->mqtt_tls == after->mqtt_tls);
    EXPECT(strcmp(before->mqtt_user, after->mqtt_user) == 0);
    EXPECT(strcmp(before->mqtt_pass, after->mqtt_pass) == 0);
    EXPECT(strcmp(before->mqtt_base, after->mqtt_base) == 0);
    EXPECT(before->ha_discovery == after->ha_discovery);
    EXPECT(strcmp(before->ha_prefix, after->ha_prefix) == 0);
}

static void expect_control_untouched(const ats_config_t *before, const ats_config_t *after)
{
    EXPECT(before->control_enabled == after->control_enabled);
    EXPECT(before->control_pin_arm == after->control_pin_arm);
    for (unsigned i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
        EXPECT(strcmp(before->control_users[i].name, after->control_users[i].name) == 0);
        EXPECT(strcmp(before->control_users[i].pin_hash, after->control_users[i].pin_hash) == 0);
        EXPECT(strcmp(before->control_users[i].pin_salt, after->control_users[i].pin_salt) == 0);
        EXPECT(before->control_users[i].area_mask == after->control_users[i].area_mask);
    }
}

static void expect_device_untouched(const ats_config_t *before, const ats_config_t *after)
{
    EXPECT(strcmp(before->dev_name, after->dev_name) == 0);
    EXPECT(strcmp(before->hostname, after->hostname) == 0);
    /* The "was it chosen or derived" flags belong to this section too: another
     * section flipping one would silently decide whether the name reaches NVS
     * at all (ats_config_save() writes "" for a defaulted field). */
    EXPECT(before->dev_name_is_default == after->dev_name_is_default);
    EXPECT(before->hostname_is_default == after->hostname_is_default);
}

/* ---- areas-in-use checkboxes -------------------------------------- */

#define PANEL_BASE "panel_addr=1&panel_pass=&poll_zone_s=0&poll_area_s=0&lang=nl&clock_sync=on"

static bool apply_panel_body(const char *extra, ats_config_t *cfg)
{
    char body[512];
    snprintf(body, sizeof(body), "%s&%s", PANEL_BASE, extra);
    ats_settings_secrets_t secrets;
    const char *error = NULL;
    return ats_settings_apply_section(ATS_SETTINGS_SECT_PANEL, body, cfg, &secrets, &error);
}

static void test_area_use_agreeing_with_derivation_stores_no_override(void)
{
    ats_config_t cfg = distinctive_cfg();
    EXPECT(apply_panel_body("area_derived=3&area1=on&area2=on", &cfg));
    EXPECT_EQ_U(cfg.area_force_on, 0);
    EXPECT_EQ_U(cfg.area_force_off, 0);
}

static void test_area_use_unticking_a_derived_area_forces_it_off(void)
{
    ats_config_t cfg = distinctive_cfg();
    EXPECT(apply_panel_body("area_derived=3&area1=on", &cfg));
    EXPECT_EQ_U(cfg.area_force_on, 0);
    EXPECT_EQ_U(cfg.area_force_off, 0x0002);   /* area 2 */
}

static void test_area_use_ticking_an_underived_area_forces_it_on(void)
{
    ats_config_t cfg = distinctive_cfg();
    EXPECT(apply_panel_body("area_derived=1&area1=on&area7=on", &cfg));
    EXPECT_EQ_U(cfg.area_force_on, 0x0040);    /* area 7 */
    EXPECT_EQ_U(cfg.area_force_off, 0);
}

static void test_area_use_missing_derived_field_can_only_add(void)
{
    /* An old form or a hand-made POST carries no area_derived. Treating it as
     * 0 makes every ticked box an explicit force-on and every unticked one a
     * no-op -- it can reveal areas, never hide them. */
    ats_config_t cfg = distinctive_cfg();
    EXPECT(apply_panel_body("area3=on", &cfg));
    EXPECT_EQ_U(cfg.area_force_on, 0x0004);
    EXPECT_EQ_U(cfg.area_force_off, 0);
}

static void test_area_use_overrides_are_replaced_not_merged(void)
{
    /* The form carries the whole picture, so a save must REPLACE both masks.
     * Merging would make an override impossible to undo from the UI. */
    ats_config_t cfg = distinctive_cfg();
    cfg.area_force_on = 0x00FF;
    cfg.area_force_off = 0xFF00;
    EXPECT(apply_panel_body("area_derived=3&area1=on&area2=on", &cfg));
    EXPECT_EQ_U(cfg.area_force_on, 0);
    EXPECT_EQ_U(cfg.area_force_off, 0);
}

static void test_area_use_untouched_by_other_sections(void)
{
    ats_config_t cfg = distinctive_cfg();
    cfg.area_force_off = 0x0020;
    ats_settings_secrets_t secrets;
    const char *error = NULL;
    EXPECT(ats_settings_apply_section(ATS_SETTINGS_SECT_MQTT,
        "mqtt_host=x&mqtt_port=1883&mqtt_user=&mqtt_pass=&mqtt_base=atsc&ha_prefix=homeassistant",
        &cfg, &secrets, &error));
    EXPECT_EQ_U(cfg.area_force_off, 0x0020);
}

/* ---- chosen vs. derived names ---------------------- */

static bool apply_device_body(const char *body, ats_config_t *cfg)
{
    ats_settings_secrets_t secrets;
    const char *error = NULL;
    return ats_settings_apply_section(ATS_SETTINGS_SECT_DEVICE, body, cfg, &secrets, &error);
}

static void test_chosen_name_is_marked_chosen(void)
{
    ats_config_t cfg = distinctive_cfg();
    cfg.dev_name_is_default = true;   /* as resolve_identity() leaves an unnamed unit */
    cfg.hostname_is_default = true;

    EXPECT(apply_device_body("dev_name=Voordeur&hostname=voordeur&web_pass=", &cfg));
    EXPECT(strcmp(cfg.dev_name, "Voordeur") == 0);
    /* Clearing the flag is the ONLY thing that lets the name reach NVS --
     * ats_config_save() writes an empty string while it is still set. */
    EXPECT(cfg.dev_name_is_default == false);
    EXPECT(cfg.hostname_is_default == false);
}

static void test_the_product_name_is_a_valid_choice(void)
{
    /* The regression this pair of flags exists for (2026-08-27):
     * resolve_identity() used to treat a name equal to the product's own as
     * "never chosen" and re-derived it on every boot, so naming a device
     * "ATS Connect" appeared not to save. Nothing here may special-case the
     * string; only the flag decides. */
    ats_config_t cfg = distinctive_cfg();
    cfg.dev_name_is_default = true;

    EXPECT(apply_device_body("dev_name=ATS+Connect&hostname=&web_pass=", &cfg));
    EXPECT(strcmp(cfg.dev_name, ATS_CFG_DEV_NAME_DEFAULT) == 0);
    EXPECT(cfg.dev_name_is_default == false);
}

static void test_a_blank_name_leaves_the_default_alone(void)
{
    /* Blank means "keep what you have" everywhere in this UI. A unit still on
     * its derived default must stay on it -- and stay marked as such, or the
     * derived name would be promoted to a stored setting by a save that never
     * touched the field. */
    ats_config_t cfg = distinctive_cfg();
    strlcpy(cfg.dev_name, "ATS Connect a4c1f8", sizeof(cfg.dev_name));
    cfg.dev_name_is_default = true;

    EXPECT(apply_device_body("dev_name=&hostname=&web_pass=", &cfg));
    EXPECT(strcmp(cfg.dev_name, "ATS Connect a4c1f8") == 0);
    EXPECT(cfg.dev_name_is_default == true);
}

/* ---- the 5-user control model -------------------------------------------- */

static bool apply_control_body(const char *body, ats_config_t *cfg, ats_settings_secrets_t *secrets,
                                const char **error)
{
    return ats_settings_apply_section(ATS_SETTINGS_SECT_CONTROL, body, cfg, secrets, error);
}

static void test_control_two_users_set_independently(void)
{
    ats_config_t cfg = distinctive_cfg();
    ats_settings_secrets_t secrets;
    const char *error = NULL;
    EXPECT(apply_control_body(
        "control_en=on&control_pin_arm=&name0=Alice&pin0=1111&areas0=1,3&"
        "name1=Bob&pin1=2222&areas1=", /* Bob: blank areas -- all areas */
        &cfg, &secrets, &error));
    EXPECT(error == NULL);
    EXPECT(strcmp(cfg.control_users[0].name, "Alice") == 0);
    EXPECT_EQ_U(cfg.control_users[0].area_mask, 0x0005); /* areas 1 and 3 */
    EXPECT(strcmp(secrets.control_pin[0], "1111") == 0);
    EXPECT(strcmp(cfg.control_users[1].name, "Bob") == 0);
    EXPECT_EQ_U(cfg.control_users[1].area_mask, 0); /* blank = no restriction */
    EXPECT(strcmp(secrets.control_pin[1], "2222") == 0);
    /* Untouched slots' PIN fields stay empty -- nothing to hash/store. */
    EXPECT(secrets.control_pin[2][0] == '\0');
}

/* Output control over MQTT -- its own checkbox,
 * independent of control_en/control_pin_arm (same "on"/absent idiom as
 * every other checkbox in this section). */
static void test_control_output_checkbox(void)
{
    ats_config_t cfg = distinctive_cfg();
    ats_settings_secrets_t secrets;
    const char *error = NULL;
    EXPECT(apply_control_body("control_en=&control_pin_arm=&control_output_en=on", &cfg, &secrets, &error));
    EXPECT(error == NULL);
    EXPECT(cfg.control_output_enabled == true);
    EXPECT(cfg.control_enabled == false); /* independent -- did not also turn this on */

    EXPECT(apply_control_body("control_en=&control_pin_arm=", &cfg, &secrets, &error));
    EXPECT(cfg.control_output_enabled == false); /* absent checkbox -- off */
}

static void test_control_duplicate_pin_rejected(void)
{
    ats_config_t before = distinctive_cfg();
    ats_config_t cfg = before;
    ats_settings_secrets_t secrets;
    const char *error = NULL;
    bool ok = apply_control_body("control_en=on&control_pin_arm=&name0=Alice&pin0=1234&name1=Bob&pin1=1234",
                                  &cfg, &secrets, &error);
    EXPECT(!ok);
    EXPECT(error != NULL);
    /* Fails closed -- nothing in cfg changed, same discipline as every
     * other section-level validation failure. */
    EXPECT(memcmp(&before, &cfg, sizeof(cfg)) == 0);
}

static void test_control_name_over_ten_chars_rejected(void)
{
    ats_config_t before = distinctive_cfg();
    ats_config_t cfg = before;
    ats_settings_secrets_t secrets;
    const char *error = NULL;
    bool ok = apply_control_body("control_en=on&control_pin_arm=&name0=ElevenCharz", &cfg, &secrets, &error);
    EXPECT(!ok);
    EXPECT(error != NULL);
    EXPECT(memcmp(&before, &cfg, sizeof(cfg)) == 0);
}

static void test_control_bad_area_list_rejected(void)
{
    ats_config_t before = distinctive_cfg();
    ats_config_t cfg = before;
    ats_settings_secrets_t secrets;
    const char *error = NULL;
    bool ok = apply_control_body("control_en=on&control_pin_arm=&name0=Alice&pin0=1234&areas0=1,17",
                                  &cfg, &secrets, &error); /* 17 is out of range -- max 16 */
    EXPECT(!ok);
    EXPECT(error != NULL);
    EXPECT(memcmp(&before, &cfg, sizeof(cfg)) == 0);
}

static void test_control_pin_and_clear_together_rejected(void)
{
    ats_config_t before = distinctive_cfg();
    ats_config_t cfg = before;
    ats_settings_secrets_t secrets;
    const char *error = NULL;
    bool ok = apply_control_body("control_en=on&control_pin_arm=&name0=Alice&pin0=1234&pin_clear0=on",
                                  &cfg, &secrets, &error);
    EXPECT(!ok);
    EXPECT(error != NULL);
    EXPECT(memcmp(&before, &cfg, sizeof(cfg)) == 0);
}

static void test_control_clear_flag_surfaces_in_secrets(void)
{
    ats_config_t cfg = distinctive_cfg();
    ats_settings_secrets_t secrets;
    const char *error = NULL;
    EXPECT(apply_control_body("control_en=on&control_pin_arm=&pin_clear0=on", &cfg, &secrets, &error));
    EXPECT(secrets.control_pin_clear[0] == true);
    for (unsigned i = 1; i < ATS_CONTROL_MAX_USERS; i++) {
        EXPECT(secrets.control_pin_clear[i] == false);
    }
}

static bool apply_ethernet_body(const char *body, ats_config_t *cfg, const char **error)
{
    ats_settings_secrets_t secrets;
    return ats_settings_apply_section(ATS_SETTINGS_SECT_ETHERNET, body, cfg, &secrets, error);
}

static void test_ethernet_dhcp_on_leaves_static_fields_untouched(void)
{
    /* distinctive_cfg() starts static (eth_dhcp=false) precisely so this
     * case can prove switching TO dhcp does not clear the stored static
     * config -- the page may render those fields disabled while DHCP is
     * checked, and a disabled <input> is never submitted at all. */
    ats_config_t before = distinctive_cfg();
    ats_config_t cfg = before;
    const char *error = NULL;
    EXPECT(apply_ethernet_body("sect=ethernet&eth_dhcp=on", &cfg, &error));
    EXPECT(cfg.eth_dhcp == true);
    EXPECT(strcmp(cfg.eth_ip, before.eth_ip) == 0);
    EXPECT(strcmp(cfg.eth_netmask, before.eth_netmask) == 0);
    EXPECT(strcmp(cfg.eth_gateway, before.eth_gateway) == 0);
    EXPECT(strcmp(cfg.eth_dns, before.eth_dns) == 0);
}

static void test_ethernet_static_valid_is_stored(void)
{
    ats_config_t cfg = distinctive_cfg();
    cfg.eth_dhcp = true; /* starting from DHCP, switching TO static */
    const char *error = NULL;
    EXPECT(apply_ethernet_body(
        "sect=ethernet&eth_ip=10.0.0.5&eth_netmask=255.255.0.0&eth_gateway=10.0.0.1&eth_dns=10.0.0.1",
        &cfg, &error));
    EXPECT(cfg.eth_dhcp == false);
    EXPECT(strcmp(cfg.eth_ip, "10.0.0.5") == 0);
    EXPECT(strcmp(cfg.eth_netmask, "255.255.0.0") == 0);
    EXPECT(strcmp(cfg.eth_gateway, "10.0.0.1") == 0);
    EXPECT(strcmp(cfg.eth_dns, "10.0.0.1") == 0);
}

static void test_ethernet_static_blank_dns_is_allowed(void)
{
    /* An empty resolver is a real, working configuration (app_config.h's own
     * field comment), not something to reject or reinterpret. */
    ats_config_t cfg = distinctive_cfg();
    const char *error = NULL;
    EXPECT(apply_ethernet_body(
        "sect=ethernet&eth_ip=10.0.0.5&eth_netmask=255.255.0.0&eth_gateway=10.0.0.1&eth_dns=",
        &cfg, &error));
    EXPECT(cfg.eth_dns[0] == '\0');
}

static void test_ethernet_static_missing_gateway_rejected(void)
{
    ats_config_t before = distinctive_cfg();
    ats_config_t cfg = before;
    const char *error = NULL;
    bool ok = apply_ethernet_body("sect=ethernet&eth_ip=10.0.0.5&eth_netmask=255.255.0.0&eth_gateway=",
                                   &cfg, &error);
    EXPECT(!ok);
    EXPECT(error != NULL);
    EXPECT(memcmp(&before, &cfg, sizeof(cfg)) == 0);
}

static void test_ethernet_static_malformed_ip_rejected(void)
{
    ats_config_t before = distinctive_cfg();
    ats_config_t cfg = before;
    const char *error = NULL;
    /* 999 is out of range for an octet, and a trailing dot is malformed --
     * both must fail the same way as a missing field. */
    bool ok = apply_ethernet_body(
        "sect=ethernet&eth_ip=10.0.0.999&eth_netmask=255.255.0.0&eth_gateway=10.0.0.1",
        &cfg, &error);
    EXPECT(!ok);
    EXPECT(error != NULL);
    EXPECT(memcmp(&before, &cfg, sizeof(cfg)) == 0);

    cfg = before;
    error = NULL;
    ok = apply_ethernet_body(
        "sect=ethernet&eth_ip=10.0.0.5&eth_netmask=255.255.0.0&eth_gateway=10.0.0.1.",
        &cfg, &error);
    EXPECT(!ok);
    EXPECT(memcmp(&before, &cfg, sizeof(cfg)) == 0);
}

static void test_ethernet_section_isolation(void)
{
    ats_config_t before = distinctive_cfg();
    ats_config_t cfg = before;
    const char *error = NULL;
    EXPECT(apply_ethernet_body(
        "sect=ethernet&eth_ip=10.0.0.5&eth_netmask=255.255.0.0&eth_gateway=10.0.0.1",
        &cfg, &error));
    expect_panel_untouched(&before, &cfg);
    expect_mqtt_untouched(&before, &cfg);
    expect_control_untouched(&before, &cfg);
    EXPECT(strcmp(cfg.wifi_ssid, before.wifi_ssid) == 0);
    EXPECT(cfg.wifi_enabled == before.wifi_enabled);
}

static void test_ethernet_section_mapping(void)
{
    EXPECT(ats_settings_section_from_str("ethernet") == ATS_SETTINGS_SECT_ETHERNET);
    EXPECT(strcmp(ats_settings_section_to_str(ATS_SETTINGS_SECT_ETHERNET), "ethernet") == 0);
    EXPECT(ats_settings_section_needs_reboot(ATS_SETTINGS_SECT_ETHERNET) == true);
}

int main(void)
{
    /* Saving MQTT alone must not touch panel/control/device fields. */
    {
        ats_config_t before = distinctive_cfg();
        ats_config_t cfg = before;
        ats_settings_secrets_t secrets;
        const char *error = NULL;
        bool ok = ats_settings_apply_section(ATS_SETTINGS_SECT_MQTT,
            "mqtt_host=new-broker&mqtt_port=1883&mqtt_user=olduser&mqtt_pass=&mqtt_base=atsc&ha_discovery=on&ha_prefix=myha",
            &cfg, &secrets, &error);
        EXPECT(ok);
        EXPECT(error == NULL);
        EXPECT(strcmp(cfg.mqtt_host, "new-broker") == 0); /* the one thing that changed */
        EXPECT(cfg.mqtt_port == 1883);
        EXPECT(cfg.mqtt_tls == false);
        EXPECT(strcmp(cfg.mqtt_user, "olduser") == 0);
        EXPECT(cfg.ha_discovery == true);
        expect_panel_untouched(&before, &cfg);
        expect_control_untouched(&before, &cfg);
        expect_device_untouched(&before, &cfg);
    }

    /* Saving Panel alone must not touch mqtt/control/device fields, and an
     * explicit address save clears the auto-detected flag. */
    {
        ats_config_t before = distinctive_cfg();
        ats_config_t cfg = before;
        ats_settings_secrets_t secrets;
        const char *error = NULL;
        bool ok = ats_settings_apply_section(ATS_SETTINGS_SECT_PANEL,
            "panel_addr=2&panel_pass=&poll_zone_s=45&poll_area_s=60&lang=en&clock_sync=on",
            &cfg, &secrets, &error);
        EXPECT(ok);
        EXPECT(cfg.panel_addr == 2);
        EXPECT(cfg.panel_addr_auto == false); /* manually set here, no longer the scan's value */
        EXPECT(cfg.poll_zone_s == 45);
        EXPECT(strcmp(cfg.lang, "en") == 0);
        expect_mqtt_untouched(&before, &cfg);
        expect_control_untouched(&before, &cfg);
        expect_device_untouched(&before, &cfg);
    }

    /* Saving Control alone must not touch panel/mqtt/device fields, and with
     * every user field blank, no user is touched either (blank = keep
     * current, same convention as every other secret in this file). */
    {
        ats_config_t before = distinctive_cfg();
        ats_config_t cfg = before;
        ats_settings_secrets_t secrets;
        const char *error = NULL;
        bool ok = ats_settings_apply_section(ATS_SETTINGS_SECT_CONTROL, "control_en=&control_pin_arm=",
            &cfg, &secrets, &error);
        EXPECT(ok);
        EXPECT(cfg.control_enabled == false); /* absent checkbox -- off, WITHIN this section */
        EXPECT(cfg.control_pin_arm == false);
        for (unsigned i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
            EXPECT(secrets.control_pin_clear[i] == false);
            EXPECT(secrets.control_pin[i][0] == '\0');
        }
        /* User 0's stored hash/salt/area_mask are untouched -- only cleared
         * by an explicit pin_clear0, never by omission. */
        EXPECT(strcmp(cfg.control_users[0].pin_hash, before.control_users[0].pin_hash) == 0);
        EXPECT(cfg.control_users[0].area_mask == before.control_users[0].area_mask);
        expect_panel_untouched(&before, &cfg);
        expect_mqtt_untouched(&before, &cfg);
        expect_device_untouched(&before, &cfg);
    }

    /* Saving Device alone must not touch panel/mqtt/control fields. */
    {
        ats_config_t before = distinctive_cfg();
        ats_config_t cfg = before;
        ats_settings_secrets_t secrets;
        const char *error = NULL;
        bool ok = ats_settings_apply_section(ATS_SETTINGS_SECT_DEVICE, "dev_name=New+Name&hostname=&web_pass=",
            &cfg, &secrets, &error);
        EXPECT(ok);
        EXPECT(strcmp(cfg.dev_name, "New Name") == 0);
        EXPECT(strcmp(cfg.hostname, "ats-connect") == 0); /* blank = keep current */
        EXPECT(secrets.web_pass[0] == '\0');
        expect_panel_untouched(&before, &cfg);
        expect_mqtt_untouched(&before, &cfg);
        expect_control_untouched(&before, &cfg);
    }

    /* Fail-closed: an unknown/missing section changes nothing at all. */
    {
        ats_config_t before = distinctive_cfg();
        ats_config_t cfg = before;
        ats_settings_secrets_t secrets;
        const char *error = NULL;
        bool ok = ats_settings_apply_section(ATS_SETTINGS_SECT_UNKNOWN, "mqtt_host=attacker&mqtt_port=1883",
            &cfg, &secrets, &error);
        EXPECT(!ok);
        EXPECT(error != NULL);
        EXPECT(memcmp(&before, &cfg, sizeof(cfg)) == 0);
    }

    /* Fail-closed within a section: an invalid panel address changes
     * nothing in that section either -- not even the fields that would
     * otherwise have validated fine (the design's "validated before any of
     * them are written" rule). */
    {
        ats_config_t before = distinctive_cfg();
        ats_config_t cfg = before;
        ats_settings_secrets_t secrets;
        const char *error = NULL;
        bool ok = ats_settings_apply_section(ATS_SETTINGS_SECT_PANEL,
            "panel_addr=9&panel_pass=&poll_zone_s=99&poll_area_s=99&lang=en&clock_sync=on",
            &cfg, &secrets, &error);
        EXPECT(!ok);
        EXPECT(error != NULL);
        EXPECT(memcmp(&before, &cfg, sizeof(cfg)) == 0);
        EXPECT(cfg.poll_zone_s == 30); /* NOT 99 -- the whole section was rejected */
    }

    /* Reboot-required classification. */
    EXPECT(ats_settings_section_needs_reboot(ATS_SETTINGS_SECT_PANEL) == true);
    EXPECT(ats_settings_section_needs_reboot(ATS_SETTINGS_SECT_MQTT) == true);
    EXPECT(ats_settings_section_needs_reboot(ATS_SETTINGS_SECT_DEVICE) == true);
    /* control_enabled is only re-checked at MQTT (re)connect time (see
     * main.c's on_mqtt_connected()), not live -- so this section needs the
     * banner too, same as the other three. */
    EXPECT(ats_settings_section_needs_reboot(ATS_SETTINGS_SECT_CONTROL) == true);

    EXPECT(ats_settings_section_from_str("mqtt") == ATS_SETTINGS_SECT_MQTT);
    EXPECT(ats_settings_section_from_str("wifi") == ATS_SETTINGS_SECT_WIFI);
    EXPECT(ats_settings_section_from_str("nonsense") == ATS_SETTINGS_SECT_UNKNOWN);
    EXPECT(ats_settings_section_from_str("") == ATS_SETTINGS_SECT_UNKNOWN);
    EXPECT(strcmp(ats_settings_section_to_str(ATS_SETTINGS_SECT_WIFI), "wifi") == 0);
    EXPECT(ats_settings_section_needs_reboot(ATS_SETTINGS_SECT_WIFI) == true);

    /* ---- the WiFi section ---- */
    {
        /* Same network, blank password: keep the stored one, and do NOT arm
         * the shortened portal fallback -- an untouched save must not turn
         * the next boot into a one-minute wait for a network nobody changed. */
        ats_config_t before = distinctive_cfg();
        ats_config_t cfg = before;
        ats_settings_secrets_t secrets;
        const char *err = NULL;
        EXPECT(ats_settings_apply_section(ATS_SETTINGS_SECT_WIFI,
                                          "sect=wifi&wifi_ssid=OldNetwork&wifi_pass=",
                                          &cfg, &secrets, &err) == true);
        EXPECT(strcmp(cfg.wifi_ssid, "OldNetwork") == 0);
        EXPECT(strcmp(cfg.wifi_pass, "oldwifipass") == 0);
        EXPECT(cfg.wifi_recheck == false);
        expect_panel_untouched(&before, &cfg);
        expect_mqtt_untouched(&before, &cfg);
        expect_control_untouched(&before, &cfg);

        /* Same network, new password: stored, and the fallback IS armed. */
        cfg = before;
        err = NULL;
        EXPECT(ats_settings_apply_section(ATS_SETTINGS_SECT_WIFI,
                                          "sect=wifi&wifi_ssid=OldNetwork&wifi_pass=newpass",
                                          &cfg, &secrets, &err) == true);
        EXPECT(strcmp(cfg.wifi_pass, "newpass") == 0);
        EXPECT(cfg.wifi_recheck == true);

        /* Different network, blank password: the new network is OPEN. The old
         * password must NOT be carried over -- it cannot be the credential
         * for a network it was never issued for, and keeping it would send
         * the device off to fail an association with nothing to explain it. */
        cfg = before;
        err = NULL;
        EXPECT(ats_settings_apply_section(ATS_SETTINGS_SECT_WIFI,
                                          "sect=wifi&wifi_ssid=CafeGuest&wifi_pass=",
                                          &cfg, &secrets, &err) == true);
        EXPECT(strcmp(cfg.wifi_ssid, "CafeGuest") == 0);
        EXPECT(cfg.wifi_pass[0] == '\0');
        EXPECT(cfg.wifi_recheck == true);

        /* Different network with a password: both stored. */
        cfg = before;
        err = NULL;
        EXPECT(ats_settings_apply_section(ATS_SETTINGS_SECT_WIFI,
                                          "sect=wifi&wifi_ssid=NewNetwork&wifi_pass=s3cret",
                                          &cfg, &secrets, &err) == true);
        EXPECT(strcmp(cfg.wifi_ssid, "NewNetwork") == 0);
        EXPECT(strcmp(cfg.wifi_pass, "s3cret") == 0);
        EXPECT(cfg.wifi_recheck == true);

        /* An empty SSID is rejected and changes nothing: clearing WiFi is the
         * "forget this network" button's job, never a side effect of a save. */
        cfg = before;
        err = NULL;
        EXPECT(ats_settings_apply_section(ATS_SETTINGS_SECT_WIFI,
                                          "sect=wifi&wifi_ssid=&wifi_pass=whatever",
                                          &cfg, &secrets, &err) == false);
        EXPECT(err != NULL);
        EXPECT(strcmp(cfg.wifi_ssid, "OldNetwork") == 0);
        EXPECT(strcmp(cfg.wifi_pass, "oldwifipass") == 0);
        EXPECT(cfg.wifi_recheck == false);
    }

    /* And the mirror of every other section's isolation check: saving a
     * non-WiFi section must never touch the credentials. */
    {
        ats_config_t before = distinctive_cfg();
        ats_config_t cfg = before;
        ats_settings_secrets_t secrets;
        const char *err = NULL;
        EXPECT(ats_settings_apply_section(ATS_SETTINGS_SECT_MQTT,
                                          "sect=mqtt&mqtt_host=new&mqtt_port=1883&mqtt_base=atsc",
                                          &cfg, &secrets, &err) == true);
        EXPECT(strcmp(cfg.wifi_ssid, before.wifi_ssid) == 0);
        EXPECT(strcmp(cfg.wifi_pass, before.wifi_pass) == 0);
        EXPECT(cfg.wifi_recheck == false);
    }

    test_chosen_name_is_marked_chosen();
    test_the_product_name_is_a_valid_choice();
    test_a_blank_name_leaves_the_default_alone();

    test_area_use_agreeing_with_derivation_stores_no_override();
    test_area_use_unticking_a_derived_area_forces_it_off();
    test_area_use_ticking_an_underived_area_forces_it_on();
    test_area_use_missing_derived_field_can_only_add();
    test_area_use_overrides_are_replaced_not_merged();
    test_area_use_untouched_by_other_sections();

    test_control_two_users_set_independently();
    test_control_output_checkbox();
    test_control_duplicate_pin_rejected();
    test_control_name_over_ten_chars_rejected();
    test_control_bad_area_list_rejected();
    test_control_pin_and_clear_together_rejected();
    test_control_clear_flag_surfaces_in_secrets();

    test_ethernet_dhcp_on_leaves_static_fields_untouched();
    test_ethernet_static_valid_is_stored();
    test_ethernet_static_blank_dns_is_allowed();
    test_ethernet_static_missing_gateway_rejected();
    test_ethernet_static_malformed_ip_rejected();
    test_ethernet_section_isolation();
    test_ethernet_section_mapping();
    return test_summary("test_web_sections");
}
