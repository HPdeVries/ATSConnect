#pragma once

/* SNTP time sync -- feeds panel_clock.c's wall-clock callback
 *  and nothing else; this firmware has no other use for
 * wall-clock time yet. ESP-IDF only (esp_netif_sntp), no host stub -- same
 * precedent as ats_mqtt_client.c/net_manager.c for a thin ESP-IDF wrapper
 * that can't be built on the host.
 *
 * Timezone is hardcoded to Europe/Amsterdam (CET/CEST, POSIX rule
 * "CET-1CEST,M3.5.0,M10.5.0/3") -- every installation this product has been
 * developed and tested against is Dutch, and the config schema
 * has no timezone field. The panel keeps LOCAL time, not UTC,
 * so this can't be skipped or left at UTC. Revisit if/when a non-NL
 * install needs this; the fix is one setenv() call plus a config field, not
 * a redesign of this module.
 */

#include <stdbool.h>

#include "ats_datetime.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts SNTP against pool.ntp.org (idempotent -- safe to call again on a
 * WiFi reconnect; only initializes the underlying esp_netif_sntp state
 * once). Call after esp_netif_init()/the default event loop exist -- same
 * precondition net_manager.h documents, since main.c calls this from
 * on_net_up() alongside MQTT. */
void ats_sntp_start(void);

/* Matches ats_panel_clock_now_cb_t (panel_clock.h): true and *out filled
 * with local wall-clock time once SNTP has synced at least once; false
 * (out untouched) before that. `ctx` is unused, present only to satisfy
 * the callback signature panel_clock.c expects. */
bool ats_sntp_get_local_now(void *ctx, ats_datetime_t *out);

#ifdef __cplusplus
}
#endif
