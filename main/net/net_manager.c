#include "net_manager.h"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "mdns.h"

#include "ats_eth.h"
#include "ats_hostname.h"

static const char *TAG = "net";

static ats_net_up_cb_t     s_up_cb;
static ats_net_down_cb_t   s_down_cb;
static void                *s_cb_ctx;
static ats_net_portal_cb_t s_portal_cb;
static void                *s_portal_cb_ctx;

static volatile bool s_up;         /* STA has an IP */
static volatile bool s_ap_active;
static bool           s_wifi_started; /* esp_wifi_start() called at least once */
static esp_timer_handle_t s_fallback_timer;
static char           s_ap_ssid[24];

static char           s_hostname[ATS_HOSTNAME_MAX];
static char           s_pretty_name[64];
static esp_netif_t   *s_sta_netif;
static esp_netif_t   *s_ap_netif;

/* Ethernet is a second, independent interface (ats_eth.c, absent entirely on
 * boards without ATS_BOARD_HAS_ETHERNET) that this module ORs into its own
 * "up" state and route-priority-arbitrates against WiFi.
 * eth_link_up() collapses to a constant `false` on a
 * WiFi-only board so every call site below reads the same either way. */
#ifdef ATS_BOARD_HAS_ETHERNET
static bool eth_link_up(void)
{
    return ats_eth_is_up();
}
#else
static bool eth_link_up(void)
{
    return false;
}
#endif

/* Fires the module's single up/down callback exactly on a genuine overall
 * transition -- called by both the WiFi and (if built) the Ethernet event
 * paths with the OR'd before/after state, so e.g. Ethernet dropping while
 * WiFi is still up never fires a spurious "down". */
static void net_state_changed(bool overall_before, bool overall_after)
{
    if (!overall_before && overall_after && s_up_cb) {
        s_up_cb(s_cb_ctx);
    } else if (overall_before && !overall_after && s_down_cb) {
        s_down_cb(s_cb_ctx);
    }
}

#ifdef ATS_BOARD_HAS_ETHERNET
static void on_eth_up(void *ctx)
{
    (void)ctx;
    /* ats_eth.c has already flipped its own internal state to up before
     * calling this, so the transition was s_up (WiFi's own state) -> true. */
    net_state_changed(s_up, true);
}

static void on_eth_down(void *ctx)
{
    (void)ctx;
    /* Symmetric: Ethernet just transitioned from up to down, so "before" was
     * unconditionally up; "after" is whatever WiFi is doing on its own. */
    net_state_changed(true, s_up);
}
#endif

static void wifi_start_if_needed(void)
{
    if (!s_wifi_started) {
        ESP_ERROR_CHECK(esp_wifi_start());
        s_wifi_started = true;
    }
}

static void start_ap(void)
{
    if (s_ap_active) {
        return;
    }
    wifi_mode_t mode = WIFI_MODE_NULL;
    if (s_wifi_started) {
        esp_wifi_get_mode(&mode);
    }
    ESP_ERROR_CHECK(esp_wifi_set_mode(mode == WIFI_MODE_STA ? WIFI_MODE_APSTA : WIFI_MODE_AP));

    wifi_config_t ap_config;
    memset(&ap_config, 0, sizeof(ap_config));
    strlcpy((char *)ap_config.ap.ssid, s_ap_ssid, sizeof(ap_config.ap.ssid));
    ap_config.ap.ssid_len = strlen(s_ap_ssid);
    ap_config.ap.channel = 1;
    ap_config.ap.authmode = WIFI_AUTH_OPEN; /* provisioning-only, physically-local AP -- the design notes names no AP password */
    ap_config.ap.max_connection = 4;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    wifi_start_if_needed();

    s_ap_active = true;
    ESP_LOGI(TAG, "portal AP '%s' up", s_ap_ssid);
    if (s_portal_cb) {
        s_portal_cb(true, s_portal_cb_ctx);
    }
}

static void stop_ap(void)
{
    if (!s_ap_active) {
        return;
    }
    s_ap_active = false;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_LOGI(TAG, "portal AP down (station connected)");
    if (s_portal_cb) {
        s_portal_cb(false, s_portal_cb_ctx);
    }
}

static uint32_t s_fallback_ms = ATS_NET_PORTAL_FALLBACK_MS;

void ats_net_set_portal_fallback_ms(uint32_t ms)
{
    s_fallback_ms = ms;
}

static void fallback_timer_cb(void *arg)
{
    (void)arg;
    if (!s_up) {
        ESP_LOGW(TAG, "no station IP after %u s -- reopening portal",
                 (unsigned)(s_fallback_ms / 1000));
        start_ap();
    }
}

static void arm_fallback_timer(void)
{
    if (!s_fallback_timer) {
        const esp_timer_create_args_t args = {
            .callback = fallback_timer_cb,
            .name = "net_portal_fallback",
        };
        ESP_ERROR_CHECK(esp_timer_create(&args, &s_fallback_timer));
    }
    esp_timer_stop(s_fallback_timer); /* no-op if not running */
    esp_timer_start_once(s_fallback_timer, (int64_t)s_fallback_ms * 1000);
}

static void disarm_fallback_timer(void)
{
    if (s_fallback_timer) {
        esp_timer_stop(s_fallback_timer);
    }
}

static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        bool before = s_up || eth_link_up();
        s_up = false;
        ESP_LOGW(TAG, "wifi disconnected -- reconnecting");
        esp_wifi_connect();
        net_state_changed(before, s_up || eth_link_up());
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        bool before = s_up || eth_link_up();
        s_up = true;
        disarm_fallback_timer();
        stop_ap();
        ESP_LOGI(TAG, "wifi up, got IP");
        net_state_changed(before, true);
    }
}

/* mDNS is global -- it covers whichever interface actually has an IP, so it
 * only needs setting up once regardless of how many interfaces this board
 * has (WiFi-only, or WiFi+Ethernet). mDNS is what actually guarantees the.
 * local name -- the DHCP hostname (set per-netif below and in
 * ats_eth_start()) only works if the router chooses to publish it (which is
 * where the previous "espressif-2.local" came from: lwIP's default
 * CONFIG_LWIP_LOCAL_HOSTNAME plus a router-side dedup suffix).
 *
 * Called once, from ats_net_start(), before any interface starts -- same
 * "before DHCP's first DISCOVER" timing requirement the per-netif hostname
 * setters have, but this one doesn't care which interface ends up with the
 * IP. Nothing here is fatal: a device that fails to register a name is
 * still fully functional at its IP address, so every call is best-effort. */
static void apply_mdns_identity(void)
{
    if (s_hostname[0] == '\0') {
        return; /* not configured -- leave the lwIP default alone */
    }

    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mdns_init failed: %s -- .local name unavailable", esp_err_to_name(err));
        return;
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(mdns_hostname_set(s_hostname));
    if (s_pretty_name[0] != '\0') {
        ESP_ERROR_CHECK_WITHOUT_ABORT(mdns_instance_name_set(s_pretty_name));
    }
    /* Advertise the web UI, so the device also shows up by name in service
     * browsers (and in Home Assistant's own network discovery) rather than
     * only answering a direct <hostname>.local lookup. Port matches
     * web_server.c's httpd default. */
    ESP_ERROR_CHECK_WITHOUT_ABORT(mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0));

    ESP_LOGI(TAG, "network name: %s.local", s_hostname);
}

/* DHCP hostname on the WiFi netifs specifically -- on the STA side it is
 * what the router publishes in its own local DNS, on the AP side it lets a
 * phone reach the captive portal by name while provisioning. Setting it
 * this early is safe because esp_netif_new() allocates the lwIP netif up
 * front (only *attaching* it to the driver waits for the interface to
 * start) and lwIP's netif_add() never clears the hostname pointer when that
 * attach later happens. Ethernet's own netif gets the same treatment in
 * ats_eth_start(), since it isn't created here. */
static void apply_wifi_netif_hostnames(void)
{
    if (s_hostname[0] == '\0') {
        return;
    }
    esp_err_t err;
    if (s_sta_netif && (err = esp_netif_set_hostname(s_sta_netif, s_hostname)) != ESP_OK) {
        ESP_LOGW(TAG, "STA hostname '%s' rejected: %s", s_hostname, esp_err_to_name(err));
    }
    if (s_ap_netif && (err = esp_netif_set_hostname(s_ap_netif, s_hostname)) != ESP_OK) {
        ESP_LOGW(TAG, "AP hostname '%s' rejected: %s", s_hostname, esp_err_to_name(err));
    }
}

static void ensure_wifi_init(void)
{
    static bool inited;
    if (inited) {
        return;
    }
    inited = true;

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    apply_wifi_netif_hostnames();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    /* Modem sleep OFF, deliberately and explicitly. esp_wifi_init()'s own
     * default is WIFI_PS_MIN_MODEM: the radio sleeps between DTIM beacons
     * and the AP buffers anything addressed to us until the next one, which
     * adds one DTIM period (typically 100-300ms, entirely the AP's choice)
     * to every inbound packet, and on APs that handle PS buffering poorly
     * costs the odd dropped frame and a TCP retransmit on top.
     *
     * Nothing here is battery powered -- this is a mains-fed bridge on a
     * wall -- so modem sleep buys us nothing at all and costs latency on
     * exactly the paths that matter: MQTT command delivery, the web UI, and
     * above all the Titan passthrough pipe, where the far end
     * is a Windows tool with its own per-frame timeouts and no interest in
     * our power budget. CONFIG_PM_ENABLE is off, so this is the only power
     * saving in play; turning it off leaves the radio simply always on.
     *
     * Must come after esp_wifi_init() (which is what installs the default)
     * and may come before esp_wifi_start() -- the setting survives into the
     * started driver. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, NULL));

    uint8_t mac[6];
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "ATS-Connect-%02X%02X%02X", mac[3], mac[4], mac[5]);
}

/* Only ever called once, from ats_net_start(), on a driver that has never
 * been started -- provisioning new STA credentials into an *already
 * running* driver used to be a second caller of this (ats_net_provision_sta,
 * removed 2026-08-14) and needed a live APSTA hot-swap. That path crashed
 * twice on real hardware (see net_manager.c's git history / the project's
 * step-10 write-up): esp_wifi_set_config(WIFI_IF_STA, ...) turns out to
 * require the mode to already include STA (ESP_ERR_WIFI_MODE otherwise),
 * but switching mode to add STA to a running driver immediately fires
 * WIFI_EVENT_STA_START, and this module's own event_handler auto-connects
 * on that event using whatever STA config is *currently* stored -- which
 * raced this function's own set_config call into ESP_ERR_WIFI_STATE
 * ("sta is connecting, cannot set config") when set first, and simply
 * couldn't be set at all (ESP_ERR_WIFI_MODE) when set second. There's no
 * ordering that satisfies both constraints on a live driver. Rebooting
 * instead (web_api.c's setup_post_handler) sidesteps the whole class of
 * race: on the next boot this function runs against a driver that has
 * never started, where set_mode -> set_config -> start is simply correct
 * (mode is set before anything can auto-connect, since nothing does until
 * esp_wifi_start() actually runs). */
static void configure_and_connect_sta(const char *ssid, const char *pass)
{
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    wifi_config_t wifi_config;
    memset(&wifi_config, 0, sizeof(wifi_config));
    strlcpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, pass, sizeof(wifi_config.sta.password));
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    s_up = false;
    wifi_start_if_needed(); /* fires WIFI_EVENT_STA_START, which event_handler answers with esp_wifi_connect() */
    arm_fallback_timer();

    ESP_LOGI(TAG, "connecting to SSID '%s'", ssid);
}

void ats_net_set_identity(const char *hostname, const char *pretty_name)
{
    strlcpy(s_hostname, hostname ? hostname : "", sizeof(s_hostname));
    strlcpy(s_pretty_name, pretty_name ? pretty_name : "", sizeof(s_pretty_name));
}

void ats_net_set_callbacks(ats_net_up_cb_t up_cb, ats_net_down_cb_t down_cb, void *ctx)
{
    s_up_cb = up_cb;
    s_down_cb = down_cb;
    s_cb_ctx = ctx;
}

void ats_net_set_portal_callback(ats_net_portal_cb_t cb, void *ctx)
{
    s_portal_cb = cb;
    s_portal_cb_ctx = ctx;
}

bool ats_net_is_up(void)
{
    return s_up || eth_link_up();
}

ats_net_active_iface_t ats_net_get_active_iface(void)
{
    /* Ethernet wins whenever it's up, regardless of WiFi -- the same
     * route-priority rule ats_eth.c's netif registration encodes. */
    if (eth_link_up()) {
        return ATS_NET_IFACE_ETHERNET;
    }
    if (s_up) {
        return ATS_NET_IFACE_WIFI;
    }
    return ATS_NET_IFACE_NONE;
}

void ats_net_get_wifi_info(ats_net_iface_info_t *out)
{
    memset(out, 0, sizeof(*out));
    /* s_sta_netif is NULL until ensure_wifi_init() has run, which it never
     * does when `wifi_enabled` is off -- so this doubles as the "is there a
     * WiFi interface at all on this device right now" test, without
     * net_manager.c having to remember the config flag separately. */
    if (s_sta_netif == NULL) {
        return;
    }
    out->present = true;
    esp_netif_ip_info_t info;
    if (s_up && esp_netif_get_ip_info(s_sta_netif, &info) == ESP_OK) {
        out->up = true;
        snprintf(out->ip, sizeof(out->ip), IPSTR, IP2STR(&info.ip));
        snprintf(out->gw, sizeof(out->gw), IPSTR, IP2STR(&info.gw));
    }
}

void ats_net_get_eth_info(ats_net_iface_info_t *out)
{
    memset(out, 0, sizeof(*out));
#ifdef ATS_BOARD_HAS_ETHERNET
    out->present = ats_eth_get_addrs(out->ip, sizeof(out->ip), out->gw, sizeof(out->gw));
    out->up = ats_eth_is_up();
#endif
}

bool ats_net_is_ap_active(void)
{
    return s_ap_active;
}

void ats_net_get_ap_ssid(char *buf, size_t len)
{
    strlcpy(buf, s_ap_ssid, len);
}

void ats_net_get_mac(uint8_t mac[6])
{
    esp_wifi_get_mac(WIFI_IF_STA, mac);
}

void ats_net_get_base_mac(uint8_t mac[6])
{
    /* esp_read_mac() reads eFuse, not driver state, so this works at any
     * point after boot. It returns exactly what the driver later programs
     * into WIFI_IF_STA, absent an esp_wifi_set_mac() override -- which this
     * firmware never does. */
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
}

void ats_net_get_ip_str(char *buf, size_t len)
{
    /* Reads whichever interface esp-netif itself has picked as the default
     * route (ats_eth.c's elevated route_prio when Ethernet is up, WiFi STA's
     * stock 100 otherwise) -- no longer hardcoded to the WiFi STA netif, per
     * the design's ("get_rssi()/get_ssid() becoming interface-typed"; this
     * accessor is the interface-agnostic one they were compared against). */
    buf[0] = '\0';
    esp_netif_t *netif = esp_netif_get_default_netif();
    if (netif == NULL) {
        return;
    }
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(netif, &info) != ESP_OK) {
        return;
    }
    snprintf(buf, len, IPSTR, IP2STR(&info.ip));
}

int8_t ats_net_get_rssi(void)
{
    wifi_ap_record_t info;
    if (!s_up || esp_wifi_sta_get_ap_info(&info) != ESP_OK) {
        return 0;
    }
    return info.rssi;
}

void ats_net_get_ssid(char *buf, size_t len)
{
    buf[0] = '\0';
    wifi_ap_record_t info;
    if (!s_up || esp_wifi_sta_get_ap_info(&info) != ESP_OK) {
        return;
    }
    strlcpy(buf, (const char *)info.ssid, len);
}

void ats_net_start(bool wifi_enabled, const char *sta_ssid, const char *sta_pass,
                    const ats_net_eth_cfg_t *eth_cfg)
{
    apply_mdns_identity();

#ifndef ATS_BOARD_HAS_ETHERNET
    /* The one setting able to make this board permanently unreachable, on a
     * board with no other way in -- never honoured here regardless of what
     * the caller passed. See net_manager.h's own note on this parameter. */
    wifi_enabled = true;
#endif

#ifdef ATS_BOARD_HAS_ETHERNET
    /* Always attempted, independently of WiFi provisioning state -- the design's
     * "both interfaces come up independently", not a mode to choose. Unlike
     * WiFi, Ethernet needs no credentials, so there is no "not configured"
     * branch here. */
    ats_eth_set_callbacks(on_eth_up, on_eth_down, NULL);
    bool eth_use_dhcp = (eth_cfg == NULL) || eth_cfg->use_dhcp;
    ats_eth_start(s_hostname, eth_use_dhcp,
                  eth_use_dhcp ? NULL : eth_cfg->ip,
                  eth_use_dhcp ? NULL : eth_cfg->netmask,
                  eth_use_dhcp ? NULL : eth_cfg->gateway,
                  eth_use_dhcp ? NULL : eth_cfg->dns);
#endif

    if (!wifi_enabled) {
        ESP_LOGI(TAG, "WiFi disabled by configuration -- radio never started");
        return;
    }

    ensure_wifi_init();

    if (sta_ssid == NULL || sta_ssid[0] == '\0') {
        start_ap();
        return;
    }

    configure_and_connect_sta(sta_ssid, sta_pass);
}
