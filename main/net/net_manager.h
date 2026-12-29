#pragma once

/* WiFi station + SoftAP provisioning, plus (on ATS_BOARD_HAS_ETHERNET
 * boards) Ethernet ("Ethernet later becomes esp_eth +
 * one esp_netif registration, with a route-priority preference [...] and no
 * changes above the network layer") and the design's provisioning flow ("SoftAP +
 * captive portal ... connect as station; AP off"). the design notes built STA-only;
 * the design notes adds AP mode and the fallback-reopen behaviour to this
 * same module, per the spec's own "9/10 split" note; the design's adds
 * Ethernet, internally, via net/ats_eth.c -- everything above net_manager
 * (web/, main.c) only ever asks it to switch modes or reads its accessors,
 * never touches esp_wifi or esp_eth directly.
 *
 * New WiFi credentials always take a reboot to apply, not a live
 * reconfiguration -- ats_net_start() is only ever called once, at boot, and
 * there is deliberately no "change STA credentials on a running driver"
 * entry point (an earlier one, ats_net_provision_sta(), crashed twice on
 * real hardware 2026-08-14 and was removed; see the long comment on
 * configure_and_connect_sta() in the .c file for the exact ESP-IDF
 * constraint that made every ordering unsafe). web_api.c's setup wizard
 * saves config then calls esp_restart() instead.
 *
 * ESP-IDF only -- unlike panel/, model/ and mqtt/'s payload-construction
 * modules, this can't be host-tested (esp_wifi has no host stub).
 *
 * Precondition: the caller (main.c) has already called esp_netif_init()
 * and esp_event_loop_create_default() exactly once -- both are generic
 * infrastructure other subsystems (MQTT) need too, so main.c owns them
 * rather than this WiFi-specific module duplicating or racing another
 * module over who calls them first.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*ats_net_up_cb_t)(void *ctx);
typedef void (*ats_net_down_cb_t)(void *ctx);
/* Fired whenever the SoftAP portal (re)opens -- at cold boot with no STA
 * credentials, or when a configured STA has failed to get an IP for
 * ATS_NET_PORTAL_FALLBACK_MS (the design's "if the station fails to connect
 * for 5 min, re-open the portal"). Lets main.c start/stop web_portal's DNS
 * hijack in step with the AP actually being reachable. */
typedef void (*ats_net_portal_cb_t)(bool ap_active, void *ctx);

#define ATS_NET_PORTAL_FALLBACK_MS (5 * 60 * 1000)

/* The same wait, shortened for the one boot after someone changed the WiFi
 * credentials from the web UI (app_config.h's `wifi_recheck`). Five minutes is
 * the right patience for a boot that fails for reasons nobody can see; it is
 * the wrong patience for a mistyped SSID with the installer standing next to
 * the device. */
#define ATS_NET_PORTAL_FALLBACK_FAST_MS (60 * 1000)

/* Overrides the fallback wait for this boot only -- nothing is persisted here.
 * Call before ats_net_start(); after that the timer is already armed. */
void ats_net_set_portal_fallback_ms(uint32_t ms);

/* Sets the names this device answers to on the network, both derived from
 * config: `hostname` is the DHCP hostname (option 12 -- what makes a router
 * publish the device in its own local DNS) and the mDNS name, so the device
 * is reachable as "<hostname>.local" whether or not the router cooperates;
 * `pretty_name` is only the mDNS service instance label a browser shows
 * (cfg->dev_name, spaces allowed).
 *
 * Call before ats_net_start(); `hostname` must already be a valid DNS label
 * (run it through ats_hostname_sanitize()). Passing NULL/empty leaves the
 * lwIP default ("espressif", which the router then dedups into
 * "espressif-2" and friends) in place. Like WiFi credentials and every
 * panel/MQTT setting, a changed hostname takes effect on the next boot --
 * the DHCP hostname is read when the interface comes up. */
void ats_net_set_identity(const char *hostname, const char *pretty_name);

/* The station MAC, read straight out of eFuse -- **valid before**
 * ats_net_start(), unlike ats_net_get_mac(), which asks the WiFi driver
 * and therefore only answers once that driver is up. Same six bytes;
 * this exists because the DHCP hostname has to be decided before the
 * interface comes up, and the hostname is derived from the MAC. */
void ats_net_get_base_mac(uint8_t mac[6]);

/* Static IPv4 addressing for the Ethernet interface, board_config.h's
 * ATS_BOARD_HAS_ETHERNET boards only -- ignored entirely (net_manager.c
 * never reads it) on any other board, same as `ats_net_start()`'s
 * `eth_cfg` parameter it feeds. `use_dhcp` true means "ignore the string
 * fields below and let the interface's default DHCP client run", which is
 * also what a NULL `eth_cfg` pointer means (see `ats_net_start()`) -- the
 * two exist because app_config.h's own default (`eth_dhcp = true`) needs a
 * value to set this to before any of the string fields have ever been
 * chosen, and "NULL" is not a value a struct field can hold. `dns` may be
 * empty even when `use_dhcp` is false -- a real, working configuration for
 * a device that never resolves a hostname (app_config.h's own field
 * comment has the reasoning). */
typedef struct {
    bool use_dhcp;
    char ip[16];
    char netmask[16];
    char gateway[16];
    char dns[16];
} ats_net_eth_cfg_t;

/* Brings up networking. Call exactly once, at boot.
 *
 * `wifi_enabled` false turns the WiFi radio off entirely -- esp_wifi_init()
 * is never called, so it costs no power and answers no probe requests.
 * **Only honoured on a board with a second interface**
 * (board_config.h's ATS_BOARD_HAS_ETHERNET): on any other board this
 * argument is ignored and WiFi starts regardless, because that is the one
 * setting able to make such a device permanently unreachable with no
 * recovery path at all. The caller (main.c) still owns deciding whether to
 * pass false; this is the last line of defence, not the only one.
 *
 * `sta_ssid` empty means "not provisioned yet" -- goes straight to AP-only,
 * and the portal stays up until the device is rebooted with real
 * credentials saved (the setup wizard's own job, via esp_restart()). A
 * non-empty `sta_ssid` starts STA-only and attempts to connect,
 * reconnecting automatically on disconnect; if it never gets an IP within
 * ATS_NET_PORTAL_FALLBACK_MS, the AP portal opens alongside it (APSTA) so
 * the device stays reachable without giving up the retry. Either way, once
 * STA gets an IP the AP (if active) is torn back down -- the design's
 * "connect as station; AP off". Neither of these apply when `wifi_enabled`
 * is false -- there is no STA, no AP, no portal, ever, on that boot.
 *
 * `eth_cfg` NULL, or `eth_cfg->use_dhcp` true, means DHCP on the Ethernet
 * interface (its default behaviour) -- ignored entirely on a board without
 * ATS_BOARD_HAS_ETHERNET. A non-NULL `eth_cfg` with `use_dhcp` false
 * applies the static IP/netmask/gateway/DNS instead, set before that
 * interface starts (same "before anything can act on it" timing every
 * other identity/address setter in this module needs). */
void ats_net_start(bool wifi_enabled, const char *sta_ssid, const char *sta_pass,
                    const ats_net_eth_cfg_t *eth_cfg);

bool ats_net_is_up(void);         /* STA has a real IP */
bool ats_net_is_ap_active(void);

/* "ATS-Connect-XXXX" from the last 3 MAC bytes -- both the SoftAP SSID and
 * the string web_api reports to the setup page. Safe to call once
 * ats_net_start() has returned. */
void ats_net_get_ap_ssid(char *buf, size_t len);

/* Fired once per genuine up<->down transition, not once per DHCP lease
 * renewal. `up_cb` fires at the point an IP has actually been obtained, so
 * a caller (MQTT) can start work in it immediately. Call before
 * ats_net_start(). */
void ats_net_set_callbacks(ats_net_up_cb_t up_cb, ats_net_down_cb_t down_cb, void *ctx);
void ats_net_set_portal_callback(ats_net_portal_cb_t cb, void *ctx);

/* Station MAC -- valid once ats_net_start() has been called (the driver
 * only needs to be initialized, not connected). Used to derive the stable
 * device ID (mqtt_topics.h's ats_mqtt_format_device_id()). */
void ats_net_get_mac(uint8_t mac[6]);

/* the status page's Connection/Network block. All three are
 * best-effort: empty string / 0 when there's nothing to report (not
 * connected, or the underlying esp_wifi/esp_netif call fails), never an
 * error return the caller has to check -- consistent with this module's
 * existing "every accessor is safe to call any time" style. */
void ats_net_get_ip_str(char *buf, size_t len);  /* dotted IPv4 of the active interface, "" if not up */
int8_t ats_net_get_rssi(void);                    /* dBm, 0 if not connected over WiFi (real RSSI is always negative) */
void ats_net_get_ssid(char *buf, size_t len);     /* the STA SSID actually associated to, "" if not connected over WiFi */

/* Which interface is actually carrying traffic right now -- on a board with
 * no second interface (board_config.h's ATS_BOARD_HAS_ETHERNET undefined),
 * this is never ETHERNET. the design's route-priority rule ("Ethernet over WiFi
 * when both are up") decides which one wins when both have a link; this
 * accessor reports the outcome, not a setting -- there is no mode to
 * configure. Used by the web UI to decide whether SSID/RSSI mean anything
 * to show. */
typedef enum {
    ATS_NET_IFACE_NONE = 0,
    ATS_NET_IFACE_WIFI,
    ATS_NET_IFACE_ETHERNET,
} ats_net_active_iface_t;

ats_net_active_iface_t ats_net_get_active_iface(void);

/* Per-interface addressing, for the status page's Connection block -- which
 * shows EVERY interface this board has, not only the one currently carrying
 * traffic. Both interfaces genuinely run at once when both are linked 
 * (they come up independently); ats_net_get_active_iface() above says which
 * one holds the default route, and these say what each of them is actually
 * addressed as. `present` is whether the interface exists on this board at
 * all -- false for Ethernet on a board without ATS_BOARD_HAS_ETHERNET, and
 * false for WiFi when the radio was never started (`wifi_enabled` off) -- and
 * is what decides whether the UI prints a line for it. `up` is whether it
 * currently holds an IP; `ip`/`gw` are "" unless it does. Best-effort and
 * always safe to call, same contract as every accessor above; `out` is
 * always fully written. */
typedef struct {
    bool present;
    bool up;
    char ip[16];
    char gw[16];
} ats_net_iface_info_t;

void ats_net_get_wifi_info(ats_net_iface_info_t *out);
void ats_net_get_eth_info(ats_net_iface_info_t *out);

#ifdef __cplusplus
}
#endif
