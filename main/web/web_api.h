#pragma once

/* The actual provisioning/config/status routes.
 * Server-rendered plain HTML forms rather than a JS single-page app talking
 * JSON -- there's no JSON *parser* anywhere in this firmware yet (json_build
 * only builds), and a form POST needs none; a JS/JSON UI is a reasonable
 * follow-up once /api/config's write side needs to be scripted, not needed
 * for this step's the design notes. GET /api/status and GET /api/config
 * still answer JSON (built with mqtt/json_build.c, already a dependency),
 * matching the design's own wording for anything that does want to script
 * against this device.
 *
 * ESP-IDF only (esp_http_server has no host stub).
 */

#include <stdbool.h>
#include <stdint.h>

#include "esp_http_server.h"
#include "net_manager.h"
#include "web_state_classify.h"

#ifdef __cplusplus
extern "C" {
#endif

/* main.c supplies live panel/MQTT state through this rather than web_api.c
 * reaching into ats_panel_session_t / mqtt directly -- same decoupling
 * panel_session.h's own callbacks use elsewhere in this codebase. All
 * fields required (no NULL checks at the call site). */
typedef struct {
    const char *(*panel_state_name)(void *ctx); /* "WAKEUP".."READY".."BACKOFF" etc, panel_session.h's own state_name() */
    bool        (*panel_ready)(void *ctx);
    unsigned    (*zone_count)(void *ctx);
    unsigned    (*area_count)(void *ctx);
    const char *(*fw_version)(void *ctx); /* "" until VERSION has completed */
    bool        (*mqtt_connected)(void *ctx);
    const char *(*device_id)(void *ctx);  /* "atsc-a4c1f8"; used by the Notifications page's Test button */
    void        *ctx;
} ats_web_status_provider_t;

void ats_web_api_set_status_provider(const ats_web_status_provider_t *provider);

/* the design's second provider -- the live status page's model access, added
 * alongside (not instead of) ats_web_status_provider_t above: that one is
 * seven scalar getters used across many pages and stays exactly as it was;
 * this one is only for /status and /api/state, which need a genuine table,
 * not a handful of scalars.
 *
 * `zone_at`/`area_at` are row-copy callbacks: called with i = 0, 1, 2, ...
 * until they return false (past the end). Each call is expected to take
 * the model mutex itself, copy exactly one row, release the mutex, and
 * return -- never held across anything this module then does with the
 * result (the design's "never hold the mutex across httpd_resp_send*()").
 * `out->source == ATS_WEB_SOURCE_NONE` communicates "the mutex timed out,
 * render this row as unknown" just as well as it communicates "this
 * zone/area has never been substantiated" -- both cases should render the
 * same way. area_mask is bit math only (bit n = area n+1, same as
 * model/panel_model.h): it is only ever turned into an array of area
 * NUMBERS in the JSON, never rendered as a bitmask or hex value. */
typedef struct {
    uint16_t number;
    char     name[40];
    bool     open, alarm, bypassed, tamper;
    bool     reports_changes;
    ats_web_source_t source;
    int64_t  age_s;      /* seconds since last_seen -- undefined when source is NONE */
    uint16_t area_mask;
    uint8_t  type;       /* raw zone-type number -- no confirmed name table exists yet, the design's own "the number only when the name is unknown" fallback */
} ats_web_zone_row_t;

typedef struct {
    uint8_t  number;
    char     name[40];
    bool     armed, alarm, exit_time, entry_time;
    ats_web_source_t source;
    int64_t  age_s;
} ats_web_area_row_t;

/* Everything else the Connection block (the design notes table A) and /api/state's
 * "link"/"net"/"mqtt"/"dev" objects need, snapshotted under ONE mutex
 * acquisition (not per field) since it's a small, bounded copy -- see
 * web_api.h's own header comment on why this is a second provider rather
 * than folded into ats_web_status_provider_t above. -1 fields mean "never
 * happened yet" (last_rx_s, clock_synced_s); "" string fields mean "not
 * applicable/not connected", never an error the caller has to check. */
typedef struct {
    /* link */
    const char *state_name;  /* "READY" etc -- support tooltip only, never the primary word shown to a customer */
    const char *state_text;  /* "connected"/"connecting"/"disconnected" -- what IS shown */
    bool        ready;
    int64_t     in_state_s;
    unsigned    reconnects;
    int64_t     last_rx_s;
    int64_t     backoff_s;
    uint8_t     addr;
    bool        addr_known;
    bool        addr_auto;
    char        fw[16];
    unsigned    zone_count, area_count, user_count;

    /* net */
    char        ssid[33];
    char        ip[16];
    int8_t      rssi;
    char        hostname[40];
    ats_net_active_iface_t iface;  /* which interface holds the default route -- SSID/RSSI only mean anything when this is WIFI */
    /* Every interface this board has, not only the active one: with both
     * linked they really do both run, each with its own address, and the
     * Connection block lists them all (the `iface` field above marks which
     * one is carrying traffic). `ip`/`ssid`/`rssi` above stay as they were --
     * they describe the ACTIVE interface and are what the rest of the UI and
     * /api/state's existing consumers read. */
    ats_net_iface_info_t wifi_if;
    ats_net_iface_info_t eth_if;

    /* mqtt */
    bool        mqtt_connected;
    char        mqtt_host[80];  /* the configured broker URI -- never a password */
    char        mqtt_base[64];

    /* device */
    int64_t     uptime_s;
    char        fw_version[16];
    uint32_t    heap, heap_min;
    bool        skew_known;
    int32_t     skew_s;
    int64_t     skew_synced_s;

    /* control/passthrough mirrors -- read-only here, the design's own note: "never a link that changes them" */
    bool        control_enabled;
    bool        control_pin_set;
    bool        control_output_enabled;
    bool        passthrough_enabled;

    /* D. Last event -- product vocabulary only, never a raw code. */
    bool        last_event_known;
    char        last_event_name[32];
    int         last_event_area;  /* 0 = none */
    int         last_event_zone;  /* 0 = none */
    int         last_event_user;  /* -1 = none */
    char        last_event_ts[32];
} ats_web_state_snapshot_t;

typedef struct {
    bool (*zone_at)(void *ctx, unsigned i, ats_web_zone_row_t *out);
    bool (*area_at)(void *ctx, unsigned i, ats_web_area_row_t *out);
    bool (*snapshot)(void *ctx, ats_web_state_snapshot_t *out);
    /* the design's "Poll now" button: sets main.c's coalescing flag. Must
     * never touch the panel link itself -- the HTTP task calling this is
     * exactly the thing the design notes forbids; the flag is consumed by panel_task,
     * which is the only task allowed to call ats_panel_session_poll_now(). */
    void (*request_poll)(void *ctx);
    /* Status page's per-area "Simulate alarm" test button: publishes a
     * synthetic alarm event for `area_number` through the exact same
     * /event + /alarm + notify pipeline a real zone-in-alarm would use, so
     * MQTT/HA/notification wiring can be verified without tripping a real
     * detector. Same rule as request_poll above -- must never touch the
     * panel link itself. Returns false if the request could not be queued
     * (e.g. several clicks already pending); the caller should report that
     * rather than pretend it queued. NULL when no such button exists to
     * back (e.g. Titan passthrough mode). */
    bool (*request_test_alarm)(void *ctx, uint8_t area_number);
    /* Status page's "Clear latched alarms" button (the alarm-latch design
     * D9): sets main.c's coalescing flag, same shape as request_poll --
     * never touches the panel link or the model from the HTTP task. This is
     * a display correction, not a panel write: it only clears the bridge's
     * own record of which zones it believes are latched, and is never an
     * MQTT command topic (the design's own reasoning: that would need the control
     * gate, and this needs none). NULL when no such button exists to back. */
    void (*request_clear_latch)(void *ctx);
    void *ctx;
} ats_web_state_provider_t;

void ats_web_api_set_state_provider(const ats_web_state_provider_t *provider);

/* Registers the setup/status routes, the sectioned settings routes
 * ("/", "/settings" GET+POST, "/service"), "/status"/"/api/state"/
 * "/api/poll", "/reboot", the "/notify" page and its
 * "/notify/add", "/notify/delete", "/notify/toggle", "/notify/test" actions
 * (the design's Notifications page), and the "/api/status", "/api/config"
 * JSON routes on `server`. */
void ats_web_api_register(httpd_handle_t server);

#ifdef __cplusplus
}
#endif
