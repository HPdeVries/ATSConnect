#pragma once

/* W5500 Ethernet over SPI -- board_config.h's ATS_BOARD_HAS_ETHERNET boards
 * only (today, the Waveshare ESP32-S3-ETH bench board). This module owns the
 * SPI bus, the esp_eth driver and its own esp_netif registration; nothing
 * above net_manager.c calls into it directly -- net_manager.c is the only
 * caller, same "nothing above this layer touches the network driver"
 * boundary net_manager.h documents for WiFi.
 *
 * Entirely absent (empty translation unit) on a board without
 * ATS_BOARD_HAS_ETHERNET, same convention as panel_control.c under
 * CONFIG_ATS_ENABLE_CONTROL=n -- everything below is wrapped in
 * `#ifdef ATS_BOARD_HAS_ETHERNET`.
 *
 * No host test coverage is possible here: esp_eth/esp_netif have no host
 * stub, same reason net_manager.c itself has none. Real-hardware-only. */

#include "board_config.h"

#ifdef ATS_BOARD_HAS_ETHERNET

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*ats_eth_up_cb_t)(void *ctx);
typedef void (*ats_eth_down_cb_t)(void *ctx);

/* Fired once per genuine up<->down transition of the Ethernet link itself,
 * same contract as net_manager.h's ats_net_set_callbacks(). Call before
 * ats_eth_start(). */
void ats_eth_set_callbacks(ats_eth_up_cb_t up_cb, ats_eth_down_cb_t down_cb, void *ctx);

/* Brings up the W5500: SPI bus, MAC/PHY, esp_netif registration, event
 * handlers. Call exactly once, at boot -- mirrors ats_net_start()'s own
 * "call once" contract. Always attempts to come up; there is no separate
 * enable/disable gate, since Ethernet needs no credentials the way WiFi
 * does (both interfaces come up independently).
 *
 * `hostname` sets the DHCP hostname on this netif before it starts, same
 * "before the first DISCOVER" timing net_manager.c's own WiFi netifs need --
 * empty/NULL leaves the lwIP default in place, best-effort like every
 * identity setter in this firmware.
 *
 * `use_dhcp` true means the interface's own default DHCP client runs (the
 * `ip`/`netmask`/`gateway`/`dns` parameters are ignored and may be NULL);
 * false applies the given static IPv4 config instead -- all three of
 * `ip`/`netmask`/`gateway` are required (net_manager.c's caller already
 * validated this; this function trusts it and does not re-check), `dns` may
 * be NULL/empty to leave DNS unset. The static config is recorded here and
 * applied on ETHERNET_EVENT_CONNECTED -- the real PHY link-up signal --
 * never before `esp_eth_start()`: esp_netif_set_ip_info() posts
 * IP_EVENT_ETH_GOT_IP whenever the lwIP netif is administratively up, which
 * it is from the moment esp_netif_new() returns, so applying it early made
 * this module claim an IP with no cable attached (fixed 2026-09-13; see
 * ats_eth.c's own comment on that event). DHCP is stopped at that same
 * point, since it is on by default on this netif's config. */
void ats_eth_start(const char *hostname, bool use_dhcp, const char *ip,
                    const char *netmask, const char *gateway, const char *dns);

bool ats_eth_is_up(void);         /* Ethernet netif has a real IP */

/* Address and default gateway of the Ethernet netif, for the status page's
 * per-interface Connection block. Returns whether the interface EXISTS at
 * all (ats_eth_start() has run and created its netif) -- a different
 * question from whether it is up, and the one the UI needs in order to
 * decide whether to print a line for it at all. Both strings are set to ""
 * when the interface exists but has no IP yet, best-effort like every
 * net_manager.h accessor; either pointer may be NULL. */
bool ats_eth_get_addrs(char *ip, size_t ip_len, char *gw, size_t gw_len);

#ifdef __cplusplus
}
#endif

#endif /* ATS_BOARD_HAS_ETHERNET */
