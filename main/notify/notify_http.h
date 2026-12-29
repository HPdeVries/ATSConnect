#pragma once

/* REST delivery + retry queue. Runs entirely on its own
 * `notify` task ("blocking HTTP lives here, nowhere else") so a
 * slow or dead endpoint never delays the panel or MQTT.
 *
 * ESP-IDF only (esp_http_client, FreeRTOS queue/task) -- ats_notify_rules.c
 * and notify_template.c hold the host-testable logic this module drives.
 */

#include <stdbool.h>
#include <stdint.h>

#include "notify_rules.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One already-rendered delivery attempt -- the body has already been
 * through ats_notify_template_render(), the caller (main.c) doesn't hand
 * this module a raw rule + event. Deliberately not `ats_notify_rule_t`
 * itself: that struct carries the *template*, this carries the *rendered
 * result*, plus a short label for logging/diagnostics. */
typedef struct {
    char                    rule_name[32];
    char                    url[128];                    /* already rendered -- {{var}}s substituted, URL-encoded */
    char                    method[8];
    ats_notify_auth_type_t  auth_type;
    char                    auth_token[64];
    char                    auth_user[48];                    /* must match ats_notify_rule_t's auth_user -- a separate, independently-sized copy is exactly what got missed the last time these grew */
    char                    auth_pass[48];                    /* must match ats_notify_rule_t's auth_pass, same reasoning */
    char                    auth_header_name[32];
    ats_notify_body_type_t  body_type;                   /* drives the Content-Type header notify_http.c sends */
    char                    body[512];                   /* already rendered, escaped per body_type */
    uint8_t                 retry_count;
    uint16_t                retry_backoff_ms;
} ats_notify_delivery_t;

/* Fired after every exhausted-retries failure, and again whenever the
 * failure count changes (a fresh failure) -- main.c uses this to publish
 * the design's `atsc/<id>/notify/failures` topic. Not fired on success. */
typedef void (*ats_notify_failure_cb_t)(uint32_t failure_count, const char *last_error, void *ctx);

/* Creates the queue (depth 32) and spawns the `notify` task
 * (priority 5, 6 KB stack). Call once, at boot. */
void ats_notify_http_init(void);

void ats_notify_http_set_failure_cb(ats_notify_failure_cb_t cb, void *ctx);

/* "OTA is the largest consumer [of concurrent TLS] --
 * pause notification delivery for its duration. The notify task is already
 * single-threaded, so only OTA needs the explicit interlock." Pausing stops
 * new deliveries from STARTING (an already in-flight HTTP attempt is left
 * to finish rather than forcibly cancelled -- esp_http_client has no clean
 * way to abort from another task, and letting one short-lived request
 * finish is a bounded, minor overlap next to what OTA itself is doing).
 * Safe to call from any task; ats/ota.c is the only caller. */
void ats_notify_http_pause(void);
void ats_notify_http_resume(void);

/* Copies `d` onto the queue for the notify task to deliver. On overflow
 * (32 already queued), drops the oldest queued item and increments a
 * separate overflow counter rather than dropping the new one --
 * an old queued alarm is no more expendable than a new one, but the queue
 * has to bound somewhere, and keeping the freshest items is the more
 * useful failure mode for a live security event stream. */
void ats_notify_http_enqueue(const ats_notify_delivery_t *d);

uint32_t ats_notify_http_failure_count(void);
uint32_t ats_notify_http_overflow_count(void);
const char *ats_notify_http_last_error(void); /* "" if nothing has failed yet */

#ifdef __cplusplus
}
#endif
