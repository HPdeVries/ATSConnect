#pragma once

/* The `publisher` task, the design notes.
 *
 * Every MQTT publish in this product used to happen inline, on whichever
 * task noticed something changed -- `panel_task` for zone/area/event
 * traffic, esp-mqtt's own event task for the post-(re)connect full state.
 * That violated the design's "no blocking network call on the panel task": esp-mqtt
 * holds its own API lock across a from-scratch connect (up to
 * `network_timeout_ms`, default 10s) and across `run_event_loop()`, so a
 * publish from `panel_task` while the broker was mid-reconnect blocked
 * `panel_task` -- and with it, the model mutex it holds for that whole call.
 * This module is the fix: one task owns every publish,
 * so the model mutex is only ever held for a handful of microseconds by
 * anyone, and a stalled broker costs this task latency, never the panel
 * session or the web dashboard.
 *
 * Two kinds of input, because they have opposite needs:
 *
 * - Intents (`ats_mqtt_publisher_mark_*`) -- retained state that's always
 *   re-derivable from current state (the model, the session, config, or a
 *   producer's own small cache): a zone/area number, or one of the fixed
 *   flags below. A coalescing SET, not a queue -- producers do a
 *   word-sized bit-set and return, and however many times the same zone (or
 *   flag) is marked between two drains, the publisher renders it once. The
 *   zone/area bitmaps are keyed by the panel's own zone/area NUMBER
 *   (1-based), not an array index -- that's what every producer already
 *   has in hand (an event's DATA1 zone number, a poll result's number).
 * - Messages (`ats_mqtt_publisher_enqueue_message`) -- event/alarm/
 *   event-important/control-result payloads, already rendered by the
 *   caller. These are NOT re-derivable later (the model doesn't remember
 *   "an alarm happened at 13:45:58"), so they go in a small ring instead of
 *   a coalescing set. Every drain pass empties the ring before touching a
 *   single intent -- alarms and events must never queue up behind a
 *   discovery republish.
 *
 * Portable C down to this line: the intent/ring bookkeeping above has no
 * ESP-IDF dependency and is exercised for real by the host suite
 * (test/host/test_mqtt_publisher.c), same discipline as web/log_buffer.c's
 * own ring. The task itself, and everything that touches the model/session/
 * config to actually render a payload, is ESP-IDF-only and lives behind the
 * `#ifdef ESP_PLATFORM` below -- there is nothing there for a host test to
 * reach, by design.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "panel_model.h" /* ATS_MODEL_MAX_ZONES / ATS_MODEL_MAX_AREAS */

#ifdef __cplusplus
extern "C" {
#endif

#define ATS_MQTT_PUB_RING_SLOTS      8   /* */
#define ATS_MQTT_PUB_MSG_PAYLOAD_MAX 512 /* matches on_event()'s own pre-that change local buffer */
#define ATS_MQTT_PUB_MSG_SUFFIX_MAX  32  /* longest today: "event/important/last" */

/* intents (retained state + discovery, always
 * re-derivable from the model) are QoS 0 -- the reconnect/READY republish
 *  is already the recovery mechanism for a lost one, and is more
 * reliable than esp-mqtt's own outbox replay since it re-derives from
 * current state instead of resending a payload that may already be stale.
 * Messages (event/alarm/event-important/control-result -- never
 * re-derivable) stay QoS 1. `availability` (online + the LWT) is neither:
 * it's published directly by ats_mqtt_client.c, hardcoded QoS 1, untouched
 * by this policy. */
#define ATS_MQTT_QOS_INTENT  0
#define ATS_MQTT_QOS_MESSAGE 1

/* the design's fixed flags -- everything that isn't a per-zone/per-area entity.
 * One bit each so several can be pending at once; FULL_STATE additionally
 * clears every zone/area bit when it's drained (below) since its own
 * render already covers them, so a reconnect landing on top of a pending
 * single-zone update doesn't publish that zone twice. */
typedef enum {
    ATS_MQTT_PUB_FLAG_PANEL_STATE      = 1u << 0, /* panel/state */
    ATS_MQTT_PUB_FLAG_PANEL_INFO       = 1u << 1, /* panel/info */
    ATS_MQTT_PUB_FLAG_CLOCK_SKEW       = 1u << 2, /* panel/clock_skew */
    ATS_MQTT_PUB_FLAG_NOTIFY_FAILURES  = 1u << 3, /* notify/failures */
    ATS_MQTT_PUB_FLAG_FULL_STATE       = 1u << 4, /* discovery + every zone/area + the three above, reconnect republish */
    /* marked only from a panel discovery that just
     * reached READY (main.c's on_state_change()) -- NOT from an MQTT
     * reconnect (on_mqtt_connected() never sets this one), which is the
     * "once per discovery, not per reconnect" rule. Deliberately a higher
     * bit than FULL_STATE, so when both are pending after the same
     * discovery, FULL_STATE's republish runs first in the same drain. */
    ATS_MQTT_PUB_FLAG_CLEANUP_RETAINED = 1u << 5,
    /* `panel/supply` -- "Panel status" plan, 2026-08-28. Unlike
     * CLOCK_SKEW, no separate cache is needed: panel_diag.c writes
     * supply_mv/supply_ma straight into the model (mirrors panel_poll.c's
     * own direct model writes), so the render side just reads the model,
     * same as PANEL_INFO. */
    ATS_MQTT_PUB_FLAG_SUPPLY            = 1u << 6,
} ats_mqtt_publisher_flag_t;

typedef struct {
    char topic_suffix[ATS_MQTT_PUB_MSG_SUFFIX_MAX]; /* joined with base/device_id by ats_mqtt_publish(), same as any other suffix */
    char payload[ATS_MQTT_PUB_MSG_PAYLOAD_MAX];
    bool retain;
} ats_mqtt_publisher_msg_t;

typedef enum {
    ATS_MQTT_PUB_WORK_NONE = 0,
    ATS_MQTT_PUB_WORK_MESSAGE,
    ATS_MQTT_PUB_WORK_ZONE,
    ATS_MQTT_PUB_WORK_AREA,
    ATS_MQTT_PUB_WORK_FLAG,
    ATS_MQTT_PUB_WORK_FAULT,
} ats_mqtt_publisher_work_kind_t;

typedef struct {
    ats_mqtt_publisher_work_kind_t kind;
    ats_mqtt_publisher_msg_t       message;     /* valid when kind == WORK_MESSAGE, already popped */
    uint16_t                       zone_number; /* valid when kind == WORK_ZONE, 1..ATS_MODEL_MAX_ZONES */
    uint8_t                        area_number; /* valid when kind == WORK_AREA, 1..ATS_MODEL_MAX_AREAS */
    ats_mqtt_publisher_flag_t      flag;        /* valid when kind == WORK_FLAG, exactly one bit */
    unsigned                       fault_index; /* valid when kind == WORK_FAULT -- index into the model's faults[] array */
} ats_mqtt_publisher_work_t;

/* ---- Producer side: word-sized writes, no allocation, never blocking.
 * Safe from any task -- panel_task, esp-mqtt's own event task, the notify
 * task, panel_clock's callback. ---- */

void ats_mqtt_publisher_mark_zone(uint16_t number);
void ats_mqtt_publisher_mark_area(uint8_t number);
void ats_mqtt_publisher_mark_flag(ats_mqtt_publisher_flag_t flag);

/* Marks one device-fault entry dirty, by its INDEX into the model's own
 * faults[] array (ATS_MODEL_MAX_FAULTS of them) -- "Panel status" plan,
 * 2026-08-28. An index, not a (family, subject) pair, for the same reason
 * zone/area marks use the panel's own number: the caller (panel_events.c's
 * event application, or main.c's diag-result callback) already has the
 * model row in hand right after creating/finding it via
 * ats_model_set_fault()/ats_model_find_fault(). No-op above
 * ATS_MODEL_MAX_FAULTS-1. */
void ats_mqtt_publisher_mark_fault(unsigned index);

/* Enqueues a pre-rendered payload (event, alarm, event/important,
 * control/result -- the design's "messages", never re-derivable from
 * current state later). Copies into a fixed ring slot -- no allocation.
 * `topic_suffix`/`payload` are truncated if they don't fit their slot
 * (shouldn't happen at today's payload sizes; defensive, not expected).
 * On overflow, drops the OLDEST queued message to make room for this one
 * and counts it -- same "oldest wins" discipline as notify_http.c's own
 * enqueue. */
void ats_mqtt_publisher_enqueue_message(const char *topic_suffix, const char *payload, bool retain);
uint32_t ats_mqtt_publisher_message_overflow_count(void);

/* panel_clock's result callback and notify_http's failure callback
 *  each produce a value nothing else remembers -- unlike zone/area
 * state, there's no model to re-read it from later. These two cache it
 * (a handful of bytes, no allocation) and mark the matching flag in one
 * call; ats_mqtt_publisher_get_*() is what the render side (ESP-IDF-only,
 * below) reads back. `known=false` clears the cached skew without marking
 * the flag -- there is nothing to publish yet. */
void ats_mqtt_publisher_set_clock_skew(bool known, int32_t skew_seconds);
bool ats_mqtt_publisher_get_clock_skew(int32_t *skew_seconds_out); /* false if never known */
void ats_mqtt_publisher_set_notify_failure(uint32_t count, const char *last_error);
void ats_mqtt_publisher_get_notify_failure(uint32_t *count_out, char *last_error_out, size_t last_error_cap);

/* ---- Consumer side: the publisher task's own loop calls this. ----
 *
 * Pure state-machine step: pops and returns the next unit of work, in
 * priority order -- every pending MESSAGE first (drained to empty before a
 * single intent is looked at), then intents (a pending flag, then the
 * lowest pending zone number, then the lowest pending area number). Two
 * marks on the same zone/area/flag between calls collapse into one result
 * here -- this function IS the coalescing the review asked for.  Returns
 * kind NONE once nothing is pending. */
ats_mqtt_publisher_work_t ats_mqtt_publisher_next_work(void);

/* which QoS a unit of work's own publish(es) should use
 * -- MESSAGE is ATS_MQTT_QOS_MESSAGE, everything else (an intent: ZONE,
 * AREA, or FLAG, including CLEANUP_RETAINED's own deletes) is
 * ATS_MQTT_QOS_INTENT. Pure and portable so the policy itself -- "messages
 * and intents get different QoS" -- is host-testable, not just an artifact
 * of which literal constant got typed at each ESP-IDF-only call site. */
int ats_mqtt_publisher_qos_for_kind(ats_mqtt_publisher_work_kind_t kind);

/* Test-only: returns every static structure to its just-booted empty state.
 * One static instance is shared by every test case linked into one binary,
 * same reason ats_log_buffer_reset() exists. */
void ats_mqtt_publisher_reset(void);

/* ---- ESP-IDF-only: the task itself, and everything that touches the
 * model/session/config to turn a unit of work into a real publish. Nothing
 * below this line is reachable from, or needed by, the host test. ---- */
#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "app_config.h"
#include "panel_session.h"

/* Everything the publisher task needs to render a dirty entity, handed in
 * once at startup -- same decoupling shape as main.c's own
 * ats_web_state_provider_t: main.c stays the only thing that
 * touches s_session/s_cfg/s_model_mux directly, and this module reaches
 * them only through this struct. `model_mutex` is taken by this module
 * itself, once per entity, released before the socket write that follows
 * (the design's row-at-a-time discipline, applied here the same way it was
 * applied to the web task) -- never held across ats_mqtt_publish*().
 * `device_id`/`cfg` are stable pointers into main.c's own static storage:
 * safe to read at any time, since neither is freed or moved for the life
 * of the program (device_id is filled in once, before MQTT ever starts;
 * cfg's fields this module reads are not runtime-mutated without a
 * reboot, app_config.h's own contract). */
typedef struct {
    SemaphoreHandle_t          model_mutex;
    const ats_panel_session_t *session;
    const ats_config_t        *cfg;
    const char                *device_id;
} ats_mqtt_publisher_deps_t;

/* Creates the `publisher` task (priority 5, 6 KB stack
 * -- the design notes: the ~1.4 KB payload[1100]/topic[160] buffers that
 * used to run on whichever task called publish_full_state() move here with
 * it). Call once, after `deps` is fully populated -- the task itself is
 * safe to start before the panel session or MQTT client exist, since it
 * does nothing until something marks an intent or enqueues a message. */
void ats_mqtt_publisher_start(const ats_mqtt_publisher_deps_t *deps);

/* Same "connected/disconnected/connecting" mapping the panel/state topic
 * and the web dashboard's /status page both need -- one
 * definition, so the two never drift apart. */
const char *ats_mqtt_publisher_panel_state_str(ats_panel_state_t state);
#endif

#ifdef __cplusplus
}
#endif
