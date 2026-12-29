#pragma once

/* Captive portal: a DNS server that answers every query
 * with the AP's own IP (192.168.4.1, the flow diagram's own number and
 * esp_netif's unconfigured default), plus a catch-all HTTP redirect so any
 * URL a phone/laptop's captive-portal detector probes lands on "/". Both
 * pieces only matter while the SoftAP is actually up -- net_manager's portal
 * callback (net_manager.h) drives ats_web_portal_start()/stop().
 *
 * ESP-IDF only (raw lwip sockets, no host stub).
 */

#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Registers the 404 -> "/" redirect on `server`. Call once, regardless of AP
 * state -- harmless in normal (STA-only) operation too, and simpler than
 * toggling it in step with the DNS task. */
void ats_web_portal_register(httpd_handle_t server);

/* Starts/stops the DNS-hijack UDP task. Safe to call redundantly (both are
 * no-ops if already in the requested state). */
void ats_web_portal_start(void);
void ats_web_portal_stop(void);

#ifdef __cplusplus
}
#endif
