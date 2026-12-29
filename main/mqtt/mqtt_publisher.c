#include "mqtt_publisher.h"

#include <stdio.h>
#include <string.h>

/* ESP_PLATFORM is defined by every ESP-IDF build and by nothing in the
 * plain-cc host build -- same signal test/host/sdkconfig.h's own header
 * comment describes for CONFIG_ATS_ENABLE_CONTROL, used here exactly like
 * web/log_buffer.c uses it for its own spinlock. Off-target both macros
 * compile to nothing: a single test binary is single-threaded, and the
 * whole point is that the intent-set/ring logic below is exercised for
 * real by the host suite, not stubbed out. */
#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"

#include "ats_mqtt_client.h"
#include "json_build.h"
#include "mqtt_discovery.h"
#include "mqtt_publish.h"
#include "mqtt_retained_cleanup.h"
#include "mqtt_topics.h"

static const char *TAG = "mqtt_pub";

static portMUX_TYPE   s_pub_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_pub_work_sem; /* wakes the task promptly on new work, see ats_mqtt_publisher_start() */
#define ATS_PUB_LOCK()   portENTER_CRITICAL_SAFE(&s_pub_lock)
#define ATS_PUB_UNLOCK() portEXIT_CRITICAL_SAFE(&s_pub_lock)
#define ATS_PUB_SIGNAL()                              \
    do {                                               \
        if (s_pub_work_sem) {                           \
            xSemaphoreGive(s_pub_work_sem);              \
        }                                                 \
    } while (0)
#else
#define ATS_PUB_LOCK()
#define ATS_PUB_UNLOCK()
#define ATS_PUB_SIGNAL()
#endif

/* ---------------------------------------------------------------------
 * Portable state: the coalescing intent set and the message ring. Every
 * function down to the "ESP-IDF-only" banner touches only these, plus the
 * lock/signal macros above (both no-ops off-target) -- no ESP-IDF type or
 * call anywhere in this section, which is what makes it host-testable.
 * ------------------------------------------------------------------- */

#define ATS_PUB_ZONE_WORDS  ((ATS_MODEL_MAX_ZONES + 31) / 32)
#define ATS_PUB_FAULT_WORDS ((ATS_MODEL_MAX_FAULTS + 31) / 32)

typedef struct {
    uint32_t zone_bits[ATS_PUB_ZONE_WORDS];   /* bit (number-1) -- ATS_MODEL_MAX_ZONES of them */
    uint32_t area_bits;                       /* bit (number-1) -- ATS_MODEL_MAX_AREAS of them, fits one word */
    uint32_t fault_bits[ATS_PUB_FAULT_WORDS]; /* bit (index) -- ATS_MODEL_MAX_FAULTS of them, "Panel status" plan */
    uint32_t flags;                           /* ats_mqtt_publisher_flag_t bitmask */
} ats_pub_intents_t;

static ats_pub_intents_t s_intents;

typedef struct {
    ats_mqtt_publisher_msg_t slots[ATS_MQTT_PUB_RING_SLOTS];
    uint8_t  head;  /* next write index */
    uint8_t  count; /* slots currently holding an unread message */
    uint32_t overflow_count;
} ats_pub_ring_t;

static ats_pub_ring_t s_ring;

static bool    s_skew_known;
static int32_t s_skew_seconds;

static uint32_t s_notify_failure_count;
static char     s_notify_last_error[96]; /* matches notify_http.c's own s_last_error size */

/* Isolates the lowest set bit of a non-zero word -- the standard unsigned
 * idiom, no signed-overflow UB. Caller guarantees v != 0. */
static uint32_t lowest_bit(uint32_t v)
{
    return v & (~v + 1u);
}

static unsigned bit_index_of(uint32_t single_bit)
{
    unsigned i = 0;
    while ((single_bit & 1u) == 0) {
        single_bit >>= 1;
        i++;
    }
    return i;
}

void ats_mqtt_publisher_mark_zone(uint16_t number)
{
    if (number == 0) {
        return; /* not a representable zone number -- nothing to mark */
    }
    if (number > ATS_MODEL_MAX_ZONES) {
        /* A real panel can number a zone above the bitmap's ceiling -- the
         * ATS4001 rig has zone 200. Silently dropping
         * the mark meant that zone's state changes never republished at
         * all (the alarm-latch design); falling back to a full-state
         * republish is O(zones) more work for a case that is rare, and
         * correct instead of invisible. */
        ats_mqtt_publisher_mark_flag(ATS_MQTT_PUB_FLAG_FULL_STATE);
        return;
    }
    unsigned word = (unsigned)(number - 1) / 32;
    uint32_t bit = 1u << ((number - 1) % 32);
    ATS_PUB_LOCK();
    s_intents.zone_bits[word] |= bit;
    ATS_PUB_UNLOCK();
    ATS_PUB_SIGNAL();
}

void ats_mqtt_publisher_mark_area(uint8_t number)
{
    if (number == 0 || number > ATS_MODEL_MAX_AREAS) {
        return;
    }
    uint32_t bit = 1u << (number - 1);
    ATS_PUB_LOCK();
    s_intents.area_bits |= bit;
    ATS_PUB_UNLOCK();
    ATS_PUB_SIGNAL();
}

void ats_mqtt_publisher_mark_flag(ats_mqtt_publisher_flag_t flag)
{
    ATS_PUB_LOCK();
    s_intents.flags |= (uint32_t)flag;
    ATS_PUB_UNLOCK();
    ATS_PUB_SIGNAL();
}

void ats_mqtt_publisher_mark_fault(unsigned index)
{
    if (index >= ATS_MODEL_MAX_FAULTS) {
        return;
    }
    unsigned word = index / 32;
    uint32_t bit = 1u << (index % 32);
    ATS_PUB_LOCK();
    s_intents.fault_bits[word] |= bit;
    ATS_PUB_UNLOCK();
    ATS_PUB_SIGNAL();
}

void ats_mqtt_publisher_enqueue_message(const char *topic_suffix, const char *payload, bool retain)
{
    ats_mqtt_publisher_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    /* strlcpy, not snprintf -- both fields are plain byte buffers here,
     * not format strings, and every caller already NUL-terminates its own
     * source (an ats_mqtt_*_payload() return or a string literal). */
    strlcpy(msg.topic_suffix, topic_suffix ? topic_suffix : "", sizeof(msg.topic_suffix));
    strlcpy(msg.payload, payload ? payload : "", sizeof(msg.payload));
    msg.retain = retain;

    ATS_PUB_LOCK();
    bool was_full = (s_ring.count == ATS_MQTT_PUB_RING_SLOTS);
    s_ring.slots[s_ring.head] = msg; /* overwrites the oldest slot in place when full -- see head's own comment below */
    s_ring.head = (uint8_t)((s_ring.head + 1) % ATS_MQTT_PUB_RING_SLOTS);
    if (was_full) {
        s_ring.overflow_count++; /* count stays at ATS_MQTT_PUB_RING_SLOTS -- nothing was freed, the oldest was just replaced */
    } else {
        s_ring.count++;
    }
    ATS_PUB_UNLOCK();
    ATS_PUB_SIGNAL();
}

uint32_t ats_mqtt_publisher_message_overflow_count(void)
{
    uint32_t v;
    ATS_PUB_LOCK();
    v = s_ring.overflow_count;
    ATS_PUB_UNLOCK();
    return v;
}

void ats_mqtt_publisher_set_clock_skew(bool known, int32_t skew_seconds)
{
    ATS_PUB_LOCK();
    s_skew_known = known;
    s_skew_seconds = skew_seconds;
    ATS_PUB_UNLOCK();
    if (known) {
        ats_mqtt_publisher_mark_flag(ATS_MQTT_PUB_FLAG_CLOCK_SKEW);
    }
}

bool ats_mqtt_publisher_get_clock_skew(int32_t *skew_seconds_out)
{
    bool known;
    ATS_PUB_LOCK();
    known = s_skew_known;
    if (known && skew_seconds_out) {
        *skew_seconds_out = s_skew_seconds;
    }
    ATS_PUB_UNLOCK();
    return known;
}

void ats_mqtt_publisher_set_notify_failure(uint32_t count, const char *last_error)
{
    ATS_PUB_LOCK();
    s_notify_failure_count = count;
    strlcpy(s_notify_last_error, last_error ? last_error : "", sizeof(s_notify_last_error));
    ATS_PUB_UNLOCK();
    ats_mqtt_publisher_mark_flag(ATS_MQTT_PUB_FLAG_NOTIFY_FAILURES);
}

void ats_mqtt_publisher_get_notify_failure(uint32_t *count_out, char *last_error_out, size_t last_error_cap)
{
    ATS_PUB_LOCK();
    if (count_out) {
        *count_out = s_notify_failure_count;
    }
    if (last_error_out && last_error_cap > 0) {
        strlcpy(last_error_out, s_notify_last_error, last_error_cap);
    }
    ATS_PUB_UNLOCK();
}

ats_mqtt_publisher_work_t ats_mqtt_publisher_next_work(void)
{
    ats_mqtt_publisher_work_t w;
    memset(&w, 0, sizeof(w));
    w.kind = ATS_MQTT_PUB_WORK_NONE;

    ATS_PUB_LOCK();

    if (s_ring.count > 0) {
        /* Oldest unread slot -- head has already moved past it by however
         * many messages were written since. */
        uint8_t read_idx = (uint8_t)((s_ring.head + ATS_MQTT_PUB_RING_SLOTS - s_ring.count) % ATS_MQTT_PUB_RING_SLOTS);
        w.message = s_ring.slots[read_idx];
        s_ring.count--;
        w.kind = ATS_MQTT_PUB_WORK_MESSAGE;
    } else if (s_intents.flags != 0) {
        uint32_t bit = lowest_bit(s_intents.flags);
        s_intents.flags &= ~bit;
        if (bit == (uint32_t)ATS_MQTT_PUB_FLAG_FULL_STATE) {
            /* Full state's own render covers every zone/area/fault on its
             * own -- drop any individual marks it would only redo a moment
             * later (the design's coalescing, applied to this case
             * too). */
            memset(s_intents.zone_bits, 0, sizeof(s_intents.zone_bits));
            s_intents.area_bits = 0;
            memset(s_intents.fault_bits, 0, sizeof(s_intents.fault_bits));
        }
        w.kind = ATS_MQTT_PUB_WORK_FLAG;
        w.flag = (ats_mqtt_publisher_flag_t)bit;
    } else {
        bool found = false;
        for (unsigned i = 0; i < ATS_PUB_ZONE_WORDS && !found; i++) {
            if (s_intents.zone_bits[i] != 0) {
                uint32_t bit = lowest_bit(s_intents.zone_bits[i]);
                s_intents.zone_bits[i] &= ~bit;
                w.kind = ATS_MQTT_PUB_WORK_ZONE;
                w.zone_number = (uint16_t)(i * 32 + bit_index_of(bit) + 1);
                found = true;
            }
        }
        if (!found && s_intents.area_bits != 0) {
            uint32_t bit = lowest_bit(s_intents.area_bits);
            s_intents.area_bits &= ~bit;
            w.kind = ATS_MQTT_PUB_WORK_AREA;
            w.area_number = (uint8_t)(bit_index_of(bit) + 1);
            found = true;
        }
        for (unsigned i = 0; i < ATS_PUB_FAULT_WORDS && !found; i++) {
            if (s_intents.fault_bits[i] != 0) {
                uint32_t bit = lowest_bit(s_intents.fault_bits[i]);
                s_intents.fault_bits[i] &= ~bit;
                w.kind = ATS_MQTT_PUB_WORK_FAULT;
                w.fault_index = i * 32 + bit_index_of(bit);
                found = true;
            }
        }
    }

    ATS_PUB_UNLOCK();
    return w;
}

int ats_mqtt_publisher_qos_for_kind(ats_mqtt_publisher_work_kind_t kind)
{
    return (kind == ATS_MQTT_PUB_WORK_MESSAGE) ? ATS_MQTT_QOS_MESSAGE : ATS_MQTT_QOS_INTENT;
}

void ats_mqtt_publisher_reset(void)
{
    ATS_PUB_LOCK();
    memset(&s_intents, 0, sizeof(s_intents));
    memset(&s_ring, 0, sizeof(s_ring));
    s_skew_known = false;
    s_skew_seconds = 0;
    s_notify_failure_count = 0;
    s_notify_last_error[0] = '\0';
    ATS_PUB_UNLOCK();
}

/* =======================================================================
 * ESP-IDF-only: the task, and everything that touches the model/session/
 * config to turn a unit of work into a real publish.
 * ===================================================================== */
#ifdef ESP_PLATFORM

static ats_mqtt_publisher_deps_t s_deps;

typedef enum {
    ATS_PUB_COPY_OK,
    ATS_PUB_COPY_NOT_FOUND,
    ATS_PUB_COPY_TIMEOUT,
} ats_pub_copy_result_t;

/* 200ms, never portMAX_DELAY -- same discipline the design notes set for the web
 * task, applied here for the same reason: this is not panel_task, and a
 * hung panel task must degrade this task's output (skip a render, retry
 * next time something marks it again), not wedge it. */
#define ATS_PUB_MODEL_TIMEOUT pdMS_TO_TICKS(200)

static ats_pub_copy_result_t copy_zone_by_number(uint16_t number, ats_model_zone_t *out)
{
    if (xSemaphoreTake(s_deps.model_mutex, ATS_PUB_MODEL_TIMEOUT) != pdTRUE) {
        return ATS_PUB_COPY_TIMEOUT;
    }
    ats_model_zone_t *z = ats_model_find_zone((ats_panel_model_t *)ats_panel_session_get_model(s_deps.session), number);
    bool found = (z != NULL);
    if (found) {
        *out = *z;
    }
    xSemaphoreGive(s_deps.model_mutex);
    return found ? ATS_PUB_COPY_OK : ATS_PUB_COPY_NOT_FOUND;
}

static ats_pub_copy_result_t copy_area_by_number(uint8_t number, ats_model_area_t *out)
{
    if (xSemaphoreTake(s_deps.model_mutex, ATS_PUB_MODEL_TIMEOUT) != pdTRUE) {
        return ATS_PUB_COPY_TIMEOUT;
    }
    ats_model_area_t *a = ats_model_find_area((ats_panel_model_t *)ats_panel_session_get_model(s_deps.session), number);
    bool found = (a != NULL);
    if (found) {
        *out = *a;
    }
    xSemaphoreGive(s_deps.model_mutex);
    return found ? ATS_PUB_COPY_OK : ATS_PUB_COPY_NOT_FOUND;
}

static ats_pub_copy_result_t copy_zone_by_index(unsigned index, ats_model_zone_t *out)
{
    if (xSemaphoreTake(s_deps.model_mutex, ATS_PUB_MODEL_TIMEOUT) != pdTRUE) {
        return ATS_PUB_COPY_TIMEOUT;
    }
    const ats_panel_model_t *m = ats_panel_session_get_model(s_deps.session);
    bool found = (index < m->zone_count);
    if (found) {
        *out = m->zones[index];
    }
    xSemaphoreGive(s_deps.model_mutex);
    return found ? ATS_PUB_COPY_OK : ATS_PUB_COPY_NOT_FOUND;
}

static ats_pub_copy_result_t copy_area_by_index(unsigned index, ats_model_area_t *out)
{
    if (xSemaphoreTake(s_deps.model_mutex, ATS_PUB_MODEL_TIMEOUT) != pdTRUE) {
        return ATS_PUB_COPY_TIMEOUT;
    }
    const ats_panel_model_t *m = ats_panel_session_get_model(s_deps.session);
    bool found = (index < m->area_count);
    if (found) {
        *out = m->areas[index];
    }
    xSemaphoreGive(s_deps.model_mutex);
    return found ? ATS_PUB_COPY_OK : ATS_PUB_COPY_NOT_FOUND;
}

static ats_pub_copy_result_t copy_output_by_index(unsigned index, ats_model_output_t *out)
{
    if (xSemaphoreTake(s_deps.model_mutex, ATS_PUB_MODEL_TIMEOUT) != pdTRUE) {
        return ATS_PUB_COPY_TIMEOUT;
    }
    const ats_panel_model_t *m = ats_panel_session_get_model(s_deps.session);
    bool found = (index < m->output_count);
    if (found) {
        *out = m->outputs[index];
    }
    xSemaphoreGive(s_deps.model_mutex);
    return found ? ATS_PUB_COPY_OK : ATS_PUB_COPY_NOT_FOUND;
}

/* Copies the fault row AND, if it hasn't been announced yet, atomically
 * flips `announced` under the same mutex hold -- the caller uses the
 * returned copy's `announced` (the value BEFORE this call) to decide
 * whether it, not some other concurrent drain, is the one that must publish
 * discovery. There is only ever one publisher task, so "concurrent" here is
 * theoretical, but the flip-under-lock costs nothing and removes any doubt. */
static ats_pub_copy_result_t copy_and_announce_fault_by_index(unsigned index, ats_model_fault_t *out)
{
    if (xSemaphoreTake(s_deps.model_mutex, ATS_PUB_MODEL_TIMEOUT) != pdTRUE) {
        return ATS_PUB_COPY_TIMEOUT;
    }
    ats_panel_model_t *m = (ats_panel_model_t *)ats_panel_session_get_model(s_deps.session);
    bool found = (index < m->fault_count);
    if (found) {
        *out = m->faults[index]; /* announced here is the PRE-flip value */
        m->faults[index].announced = true;
    }
    xSemaphoreGive(s_deps.model_mutex);
    return found ? ATS_PUB_COPY_OK : ATS_PUB_COPY_NOT_FOUND;
}

const char *ats_mqtt_publisher_panel_state_str(ats_panel_state_t s)
{
    switch (s) {
    case ATS_PANEL_DISCOVERY:
    case ATS_PANEL_READY:
        return "connected";
    case ATS_PANEL_BACKOFF:
        return "disconnected";
    default:
        return "connecting";
    }
}

/* Publishes the three zone topics from an already-copied, already-outside-
 * the-mutex row -- shared by the single-zone (WORK_ZONE) and full-state
 * paths so there is exactly one place that knows the topic shapes. */
static void publish_zone_payloads(const ats_model_zone_t *z)
{
    char suffix[32];

    /* A model row whose `source` is still NONE has been through
     * enter_discovery()'s wipe and has NOT yet been substantiated by the
     * startup seed poll -- its runtime fields are zeros, not observations.
     * Publishing them anyway states `closed`/`OFF` as fact, and for the area
     * twin below the same bug states `disarmed` while the panel is armed.
     *
     * Seen live on the ATS2001 2026-08-27: a bridge rebooted while an area
     * was armed published `disarmed`, then `armed_away` one second later
     * when the seed poll answered. Retained topics keep their previous value
     * meanwhile, which is stale but at least was once true; a fabricated
     * default never was. The window is about one second, and one second of
     * "the building is unsecured" is exactly the second that matters.
     *
     * Attributes/discovery still publish -- those are configuration, which
     * discovery DID substantiate. Only the state topics wait. */
    if (z->source == ATS_MODEL_SOURCE_NONE) {
        char attrs_only[320];
        ats_mqtt_zone_attributes_payload(z, attrs_only, sizeof(attrs_only));
        snprintf(suffix, sizeof(suffix), "zone/%u/attributes", (unsigned)z->number);
        ats_mqtt_publish(suffix, attrs_only, true, ATS_MQTT_QOS_INTENT);
        return;
    }

    /* the per-zone availability topic decides whether the open/closed
     * entity is believable at all. Published before the state so a zone that
     * has just expired never shows a fresh-looking value first. */
    int64_t age_s = (z->source == ATS_MODEL_SOURCE_NONE)
                        ? INT64_MAX
                        : ((esp_timer_get_time() / 1000) - z->last_seen_ms) / 1000;
    bool stale = ats_zone_state_is_stale(z, s_deps.cfg->poll_zone_s, age_s);
    snprintf(suffix, sizeof(suffix), "zone/%u/availability", (unsigned)z->number);
    ats_mqtt_publish(suffix, stale ? "offline" : "online", true, ATS_MQTT_QOS_INTENT);

    snprintf(suffix, sizeof(suffix), "zone/%u/state", (unsigned)z->number);
    ats_mqtt_publish(suffix, ats_mqtt_zone_state_payload(z), true, ATS_MQTT_QOS_INTENT);

    char attrs[320];
    ats_mqtt_zone_attributes_payload(z, attrs, sizeof(attrs));
    snprintf(suffix, sizeof(suffix), "zone/%u/attributes", (unsigned)z->number);
    ats_mqtt_publish(suffix, attrs, true, ATS_MQTT_QOS_INTENT);

    snprintf(suffix, sizeof(suffix), "zone/%u/bypass/state", (unsigned)z->number);
    ats_mqtt_publish(suffix, ats_mqtt_zone_bypass_state_payload(z), true, ATS_MQTT_QOS_INTENT);

    snprintf(suffix, sizeof(suffix), "zone/%u/alarm/state", (unsigned)z->number);
    ats_mqtt_publish(suffix, ats_mqtt_zone_alarm_state_payload(z), true, ATS_MQTT_QOS_INTENT);
}

static void publish_area_payloads(const ats_model_area_t *a)
{
    char suffix[32];

    /* Same rule as publish_zone_payloads() above, and this is the half that
     * matters most: an unsubstantiated area publishes `disarmed`. */
    if (a->source == ATS_MODEL_SOURCE_NONE) {
        char attrs_only[320];
        ats_mqtt_area_attributes_payload(a, attrs_only, sizeof(attrs_only));
        snprintf(suffix, sizeof(suffix), "area/%u/attributes", (unsigned)a->number);
        ats_mqtt_publish(suffix, attrs_only, true, ATS_MQTT_QOS_INTENT);
        return;
    }

    snprintf(suffix, sizeof(suffix), "area/%u/state", (unsigned)a->number);
    ats_mqtt_publish(suffix, ats_mqtt_area_state_payload(a), true, ATS_MQTT_QOS_INTENT);

    char attrs[320];
    ats_mqtt_area_attributes_payload(a, attrs, sizeof(attrs));
    snprintf(suffix, sizeof(suffix), "area/%u/attributes", (unsigned)a->number);
    ats_mqtt_publish(suffix, attrs, true, ATS_MQTT_QOS_INTENT);
}

static void render_and_publish_zone(uint16_t number)
{
    ats_model_zone_t z;
    ats_pub_copy_result_t r = copy_zone_by_number(number, &z);
    if (r == ATS_PUB_COPY_TIMEOUT) {
        ESP_LOGW(TAG, "zone %u: model busy, skipping this pass", (unsigned)number);
    }
    if (r != ATS_PUB_COPY_OK) {
        return;
    }
    publish_zone_payloads(&z);
}

static void render_and_publish_area(uint8_t number)
{
    ats_model_area_t a;
    ats_pub_copy_result_t r = copy_area_by_number(number, &a);
    if (r == ATS_PUB_COPY_TIMEOUT) {
        ESP_LOGW(TAG, "area %u: model busy, skipping this pass", (unsigned)number);
    }
    if (r != ATS_PUB_COPY_OK) {
        return;
    }
    publish_area_payloads(&a);
}

/* Shared by render_and_publish_fault() (single-fault WORK_FAULT) and
 * render_and_publish_full_state()'s own fault loop -- one place that knows
 * the discovery object_id/topic shape, same pattern as
 * publish_zone_payloads()/publish_area_payloads() above. */
/* Forward-declared: defined below, next to publish_discovery() (its other
 * caller); render_and_publish_fault() below needs it earlier in the file. */
static ats_mqtt_discovery_ctx_t build_discovery_ctx(const char *sw_version);

static void publish_fault_discovery(const ats_mqtt_discovery_ctx_t *ctx, const ats_model_fault_t *f)
{
    /* 400 was too small: the default device_id/dev_name/mqtt_base already
     * produce a ~490-525 byte payload (measured against the longest family
     * name, "dgp_battery_missing"), and json_build.c's overflow behaviour on
     * a too-small buffer is to hand back an EMPTY string, not a truncated
     * one. ats_mqtt_publish_raw() then retained-publishes that empty string
     * to the HA discovery config topic -- which publish_empty_zone_entity()
     * elsewhere in this file uses as the deliberate "delete this entity"
     * signal. So every fault discovery publish was silently telling HA to
     * remove the entity it had just described, while the separate (small)
     * state topic kept publishing correctly -- found 2026-08-29 from exactly
     * that symptom. test_mqtt_discovery.c's own test uses a 640-byte buffer
     * and never exercised this call site's smaller one. 900 leaves headroom
     * for a longer custom `mqtt_base`/`ha_prefix`/`dev_name` too. */
    char topic[160], payload[900], object_id[40];
    snprintf(object_id, sizeof(object_id), "fault_%s_%u", ats_fault_family_name(f->family), (unsigned)f->subject);
    ats_mqtt_topic_ha_config(ctx->discovery_prefix, "binary_sensor", s_deps.device_id, object_id, topic, sizeof(topic));
    ats_mqtt_discovery_fault_payload(ctx, f->family, f->subject, payload, sizeof(payload));
    ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);
}

static void publish_fault_state(const ats_model_fault_t *f)
{
    char suffix[48];
    snprintf(suffix, sizeof(suffix), "fault/%s/%u/state", ats_fault_family_name(f->family), (unsigned)f->subject);
    ats_mqtt_publish(suffix, ats_mqtt_fault_state_payload(f), true, ATS_MQTT_QOS_INTENT);
}

/* Single-fault render, "Panel status" plan, 2026-08-28 -- mirrors
 * render_and_publish_zone()/render_and_publish_area(), but a fault entity's
 * discovery is published lazily, the first time this fires for it (not
 * during the fixed zone/area discovery loop, since faults are discovered
 * dynamically over the session's life, not all at READY): the state topic
 * publishes every time, discovery only when `announced` was still false. */
static void render_and_publish_fault(unsigned index)
{
    ats_model_fault_t f;
    ats_pub_copy_result_t r = copy_and_announce_fault_by_index(index, &f);
    if (r == ATS_PUB_COPY_TIMEOUT) {
        ESP_LOGW(TAG, "fault %u: model busy, skipping this pass", index);
    }
    if (r != ATS_PUB_COPY_OK) {
        return;
    }
    if (!f.announced) { /* pre-flip value -- true means this call just announced it */
        char version[16];
        if (xSemaphoreTake(s_deps.model_mutex, ATS_PUB_MODEL_TIMEOUT) == pdTRUE) {
            strlcpy(version, s_deps.session->version_str, sizeof(version));
            xSemaphoreGive(s_deps.model_mutex);
        } else {
            version[0] = '\0';
        }
        ats_mqtt_discovery_ctx_t ctx = build_discovery_ctx(version);
        publish_fault_discovery(&ctx, &f);
    }
    publish_fault_state(&f);
}

static void render_and_publish_supply(void)
{
    bool    known;
    int32_t mv, ma;

    if (xSemaphoreTake(s_deps.model_mutex, ATS_PUB_MODEL_TIMEOUT) != pdTRUE) {
        ESP_LOGW(TAG, "panel/supply: model busy, skipping this pass");
        return;
    }
    const ats_panel_model_t *m = ats_panel_session_get_model(s_deps.session);
    known = m->supply_known;
    mv = m->supply_mv;
    ma = m->supply_ma;
    xSemaphoreGive(s_deps.model_mutex);

    char payload[96];
    if (ats_mqtt_supply_payload(known, mv, ma, payload, sizeof(payload)) == 0) {
        return; /* nothing measured yet this boot */
    }
    ats_mqtt_publish("panel/supply", payload, true, ATS_MQTT_QOS_INTENT);
}

static void render_and_publish_panel_state(void)
{
    if (xSemaphoreTake(s_deps.model_mutex, ATS_PUB_MODEL_TIMEOUT) != pdTRUE) {
        ESP_LOGW(TAG, "panel/state: model busy, skipping this pass");
        return;
    }
    ats_panel_state_t st = ats_panel_session_get_state(s_deps.session);
    xSemaphoreGive(s_deps.model_mutex);
    ats_mqtt_publish("panel/state", ats_mqtt_publisher_panel_state_str(st), true, ATS_MQTT_QOS_INTENT);
}

static void render_and_publish_panel_info(void)
{
    char     version[16];
    uint8_t  addr;
    unsigned zone_count, area_count;

    if (xSemaphoreTake(s_deps.model_mutex, ATS_PUB_MODEL_TIMEOUT) != pdTRUE) {
        ESP_LOGW(TAG, "panel/info: model busy, skipping this pass");
        return;
    }
    strlcpy(version, s_deps.session->version_str, sizeof(version));
    const ats_panel_model_t *m = ats_panel_session_get_model(s_deps.session);
    zone_count = m->zone_count;
    area_count = m->area_count;
    addr = s_deps.cfg->panel_addr; /* config, not model -- read under the same lock anyway, matching web_state_snapshot()'s own precedent */
    xSemaphoreGive(s_deps.model_mutex);

    char info[128];
    ats_mqtt_panel_info_payload(version, addr, zone_count, area_count, info, sizeof(info));
    ats_mqtt_publish("panel/info", info, true, ATS_MQTT_QOS_INTENT);
}

static void render_and_publish_clock_skew(void)
{
    int32_t seconds;
    if (!ats_mqtt_publisher_get_clock_skew(&seconds)) {
        return; /* no sync has completed yet this boot -- nothing to publish */
    }
    char payload[16];
    ats_mqtt_clock_skew_payload(seconds, payload, sizeof(payload));
    ats_mqtt_publish("panel/clock_skew", payload, true, ATS_MQTT_QOS_INTENT);
}

static void render_and_publish_notify_failures(void)
{
    uint32_t count;
    char     last_error[96];
    ats_mqtt_publisher_get_notify_failure(&count, last_error, sizeof(last_error));

    char esc[150];
    ats_json_escape(last_error, esc, sizeof(esc));
    char payload[220];
    snprintf(payload, sizeof(payload), "{\"count\":%u,\"last_error\":\"%s\"}", (unsigned)count, esc);
    ats_mqtt_publish("notify/failures", payload, true, ATS_MQTT_QOS_INTENT); /* */
}

static ats_mqtt_discovery_ctx_t build_discovery_ctx(const char *sw_version)
{
    ats_mqtt_discovery_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    strlcpy(ctx.device_id, s_deps.device_id, sizeof(ctx.device_id));
    ctx.mqtt_base = s_deps.cfg->mqtt_base;
    ctx.discovery_prefix = s_deps.cfg->ha_prefix;
    ctx.dev_name = s_deps.cfg->dev_name;
    ctx.sw_version = sw_version;
#if CONFIG_ATS_ENABLE_CONTROL
    ctx.control_enabled = s_deps.cfg->control_enabled;
    ctx.control_output_enabled = s_deps.cfg->control_output_enabled;
#else
    ctx.control_enabled = false; /* the build itself can't act on it either way */
    ctx.control_output_enabled = false;
#endif
    /* Read unconditionally, same as main.c's pre-that change discovery_ctx() did --
     * ats_mqtt_discovery_area_payload() only ever consults these inside its
     * is_alarm_panel branch, itself gated on ctx.control_enabled. */
    ctx.pin_set = false;
    for (unsigned i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
        if (s_deps.cfg->control_users[i].pin_hash[0] != '\0') {
            ctx.pin_set = true;
            break;
        }
    }
    ctx.pin_arm = s_deps.cfg->control_pin_arm;
    return ctx;
}

/* Home Assistant discovery for every currently-known zone/area plus the
 * fixed panel sensors -- moved verbatim from main.c's pre-that change
 * publish_full_state(), just reading each zone/area through
 * copy_zone_by_index()/copy_area_by_index() (mutex taken, released before
 * the ats_mqtt_publish_raw() that follows) instead of a live model
 * pointer. */
static void publish_discovery(const ats_mqtt_discovery_ctx_t *ctx, unsigned zone_count, unsigned area_count,
                               unsigned output_count)
{
    char topic[160];
    /* 1100, not 640 -- the important-event entity's discovery payload
     *  carries a generated event_types array and runs to
     * ~1000 bytes, the biggest payload this function builds. This buffer
     * (and topic[160] above) is the ~1.4 KB the design notes moved onto
     * this task's own 6 KB stack. */
    /* 1400: the event/important payload's generated `event_types` array
     *  is the biggest thing this builds, measured at 1167 bytes on
     * 2026-08-27 after five arm/disarm codes joined the vocabulary -- which is
     * 67 over the previous 1100 and would have shipped a TRUNCATED discovery
     * payload. Re-measure when curating event_vocab.c; the host test does it
     * for you. */
    char payload[1400];

    const char *area_component = ats_mqtt_discovery_area_component(ctx->control_enabled);
    const char *area_component_alt = ats_mqtt_discovery_area_component(!ctx->control_enabled);

    for (unsigned i = 0; i < zone_count; i++) {
        ats_model_zone_t z;
        if (copy_zone_by_index(i, &z) != ATS_PUB_COPY_OK) {
            continue;
        }
        char object_id[24];
        snprintf(object_id, sizeof(object_id), "zone_%u", (unsigned)z.number);
        ats_mqtt_topic_ha_config(ctx->discovery_prefix, "binary_sensor", s_deps.device_id, object_id, topic, sizeof(topic));
        ats_mqtt_discovery_zone_payload(ctx, &z, payload, sizeof(payload));
        ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);

        /* Bypass switch -- published only when control is on
         * AND no PIN is set; an empty retained payload otherwise,
         * unconditionally every publish so this self-heals in every
         * direction, not just on the transition. */
        char bypass_object_id[32];
        snprintf(bypass_object_id, sizeof(bypass_object_id), "zone_%u_bypass", (unsigned)z.number);
        ats_mqtt_topic_ha_config(ctx->discovery_prefix, "switch", s_deps.device_id, bypass_object_id, topic, sizeof(topic));
        if (ctx->control_enabled && !ctx->pin_set) {
            ats_mqtt_discovery_zone_bypass_payload(ctx, &z, payload, sizeof(payload));
            ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);
        } else {
            ats_mqtt_publish_raw(topic, "", true, ATS_MQTT_QOS_INTENT);
        }

        /* Alarm latch, build plan Stage 1 (D2) -- unconditional, no
         * control_enabled/pin_set gating; it's a read-only sensor, not a
         * command surface. */
        char alarm_object_id[32];
        snprintf(alarm_object_id, sizeof(alarm_object_id), "zone_%u_alarm", (unsigned)z.number);
        ats_mqtt_topic_ha_config(ctx->discovery_prefix, "binary_sensor", s_deps.device_id, alarm_object_id, topic,
                                  sizeof(topic));
        ats_mqtt_discovery_zone_alarm_payload(ctx, &z, payload, sizeof(payload));
        ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);
    }
    for (unsigned i = 0; i < area_count; i++) {
        ats_model_area_t a;
        if (copy_area_by_index(i, &a) != ATS_PUB_COPY_OK) {
            continue;
        }
        if (!a.enabled) {
            continue; /* not in use -- no entity, and that change's cleanup removes any it already made */
        }
        char object_id[24];
        snprintf(object_id, sizeof(object_id), "area_%u", (unsigned)a.number);

        ats_mqtt_topic_ha_config(ctx->discovery_prefix, area_component, s_deps.device_id, object_id, topic, sizeof(topic));
        ats_mqtt_discovery_area_payload(ctx, &a, payload, sizeof(payload));
        ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);

        /* delete the alternative component's retained config,
         * unconditionally, every publish -- not only on change. */
        ats_mqtt_topic_ha_config(ctx->discovery_prefix, area_component_alt, s_deps.device_id, object_id, topic, sizeof(topic));
        ats_mqtt_publish_raw(topic, "", true, ATS_MQTT_QOS_INTENT);
    }

    ats_mqtt_topic_ha_config(ctx->discovery_prefix, "sensor", s_deps.device_id, "panel_state", topic, sizeof(topic));
    ats_mqtt_discovery_panel_state_payload(ctx, payload, sizeof(payload));
    ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);

    ats_mqtt_topic_ha_config(ctx->discovery_prefix, "sensor", s_deps.device_id, "panel_version", topic, sizeof(topic));
    ats_mqtt_discovery_panel_version_payload(ctx, payload, sizeof(payload));
    ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);

    ats_mqtt_topic_ha_config(ctx->discovery_prefix, "sensor", s_deps.device_id, "panel_clock_skew", topic, sizeof(topic));
    ats_mqtt_discovery_panel_clock_skew_payload(ctx, payload, sizeof(payload));
    ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);

    /* Panel supply voltage/current, "Panel status" plan, 2026-08-28. */
    ats_mqtt_topic_ha_config(ctx->discovery_prefix, "sensor", s_deps.device_id, "panel_supply_voltage", topic, sizeof(topic));
    ats_mqtt_discovery_supply_voltage_payload(ctx, payload, sizeof(payload));
    ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);

    ats_mqtt_topic_ha_config(ctx->discovery_prefix, "sensor", s_deps.device_id, "panel_supply_current", topic, sizeof(topic));
    ats_mqtt_discovery_supply_current_payload(ctx, payload, sizeof(payload));
    ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);

    /* "Run diagnosis now" / "Sync panel clock now" -- always available, not
     * gated on control_enabled (mqtt_discovery.h's own doc comment on why). */
    ats_mqtt_topic_ha_config(ctx->discovery_prefix, "button", s_deps.device_id, "run_diagnosis", topic, sizeof(topic));
    ats_mqtt_discovery_run_diagnosis_button_payload(ctx, payload, sizeof(payload));
    ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);

    ats_mqtt_topic_ha_config(ctx->discovery_prefix, "button", s_deps.device_id, "sync_clock", topic, sizeof(topic));
    ats_mqtt_discovery_sync_clock_button_payload(ctx, payload, sizeof(payload));
    ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);

    /* Control result sensor -- published only when
     * control is on, same self-healing delete-on-toggle rule as the bypass
     * switches above. */
    ats_mqtt_topic_ha_config(ctx->discovery_prefix, "sensor", s_deps.device_id, "control_result", topic, sizeof(topic));
    if (ctx->control_enabled) {
        ats_mqtt_discovery_control_result_payload(ctx, payload, sizeof(payload));
        ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);
    } else {
        ats_mqtt_publish_raw(topic, "", true, ATS_MQTT_QOS_INTENT);
    }

    /* Output switches -- the operator-entered output
     * list (2026-09-02, replaces the old fixed 1-16 range), gated on their
     * OWN checkbox (control_output_enabled), independent of control_enabled
     * above. Same self-healing delete-on-toggle rule as the other switches:
     * a real payload when on, an empty retained one when off, every publish. */
    for (unsigned i = 0; i < output_count; i++) {
        ats_model_output_t o;
        if (copy_output_by_index(i, &o) != ATS_PUB_COPY_OK) {
            continue;
        }
        char output_object_id[16];
        snprintf(output_object_id, sizeof(output_object_id), "output_%u", (unsigned)o.number);
        ats_mqtt_topic_ha_config(ctx->discovery_prefix, "switch", s_deps.device_id, output_object_id, topic, sizeof(topic));
        if (ctx->control_output_enabled) {
            ats_mqtt_discovery_output_payload(ctx, o.number, payload, sizeof(payload));
            ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);
        } else {
            ats_mqtt_publish_raw(topic, "", true, ATS_MQTT_QOS_INTENT);
        }
    }

    /* two entities off the important-events log. */
    ats_mqtt_topic_ha_config(ctx->discovery_prefix, "event", s_deps.device_id, "event_important", topic, sizeof(topic));
    ats_mqtt_discovery_event_important_payload(ctx, payload, sizeof(payload));
    ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);

    ats_mqtt_topic_ha_config(ctx->discovery_prefix, "sensor", s_deps.device_id, "event_important_last", topic, sizeof(topic));
    ats_mqtt_discovery_event_important_sensor_payload(ctx, payload, sizeof(payload));
    ats_mqtt_publish_raw(topic, payload, true, ATS_MQTT_QOS_INTENT);
}

/* Called on every MQTT (re)connect and every DISCOVERY->READY transition
 * (main.c marks ATS_MQTT_PUB_FLAG_FULL_STATE from both), since either one
 * might happen first -- WiFi/broker and the RS232 handshake are
 * independent. Idempotent (every publish here is retained), which is what
 * lets a broker restart or a panel reconnect self-heal without a device
 * reboot -- moved verbatim from main.c's pre-that change publish_full_state(). */
static void render_and_publish_full_state(void)
{
    if (!ats_mqtt_is_connected()) {
        return;
    }

    char     version[16];
    unsigned zone_count, area_count, output_count, fault_count;
    bool     ha_discovery;

    if (xSemaphoreTake(s_deps.model_mutex, ATS_PUB_MODEL_TIMEOUT) != pdTRUE) {
        ESP_LOGW(TAG, "full_state: model busy, skipping this pass (re-armed by the next reconnect/READY)");
        return;
    }
    strlcpy(version, s_deps.session->version_str, sizeof(version));
    const ats_panel_model_t *m = ats_panel_session_get_model(s_deps.session);
    zone_count = m->zone_count;
    area_count = m->area_count;
    output_count = m->output_count;
    fault_count = m->fault_count;
    ha_discovery = s_deps.cfg->ha_discovery;
    xSemaphoreGive(s_deps.model_mutex);

    /* panel/state, panel/info, panel/clock_skew and panel/supply publish
     * themselves via their own render_and_publish_*() below, each with its
     * own fresh mutex take -- no need to duplicate their reads here. */
    ats_mqtt_discovery_ctx_t ctx = build_discovery_ctx(version);

    if (ha_discovery) {
        publish_discovery(&ctx, zone_count, area_count, output_count);
    }

    render_and_publish_panel_state();
    render_and_publish_panel_info();
    render_and_publish_clock_skew();
    render_and_publish_supply();

    for (unsigned i = 0; i < zone_count; i++) {
        ats_model_zone_t z;
        if (copy_zone_by_index(i, &z) == ATS_PUB_COPY_OK) {
            publish_zone_payloads(&z);
        }
    }
    for (unsigned i = 0; i < area_count; i++) {
        ats_model_area_t a;
        if (copy_area_by_index(i, &a) == ATS_PUB_COPY_OK && a.enabled) {
            publish_area_payloads(&a);
        }
    }
    /* Every fault already known re-announces its discovery unconditionally
     * here (self-heal on reconnect, same as zones/areas) -- NOT gated on
     * `announced`, unlike the single-fault WORK_FAULT path, since the whole
     * point of a full-state republish is recovering from a broker that may
     * have lost a retained config it never persists anywhere else. */
    if (ha_discovery) {
        for (unsigned i = 0; i < fault_count; i++) {
            ats_model_fault_t f;
            if (copy_and_announce_fault_by_index(i, &f) == ATS_PUB_COPY_OK) {
                publish_fault_discovery(&ctx, &f);
                publish_fault_state(&f);
            }
        }
    }
}

/* persisted object-id sets, same NVS namespace
 * app_config.c already uses ("ats", not a dedicated one: this is one more
 * pair of keys in the config blob, not a separate concern). A missing blob
 * (first boot ever, or NVS erased) is not an error -- `out` is already
 * zeroed by the caller, which is the correct "nothing published before"
 * starting state. */
static void load_published_set(ats_cleanup_set_t *out)
{
    ats_cleanup_set_clear(out);
    nvs_handle_t h;
    if (nvs_open("ats", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t zlen = sizeof(out->zone_bits);
    nvs_get_blob(h, "ha_pub_zones", out->zone_bits, &zlen);
    size_t alen = sizeof(out->area_bits);
    nvs_get_blob(h, "ha_pub_areas", &out->area_bits, &alen);
    size_t olen = sizeof(out->output_bits);
    nvs_get_blob(h, "ha_pub_outs", &out->output_bits, &olen);
    nvs_close(h);
}

/* `include_zone_area`: false when the zone/area guard tripped this pass
 * (ats_cleanup_diff()'s own doc comment) -- the zone/area NVS keys are then
 * left untouched (the stale-but-correct set stays for the next
 * genuinely-complete discovery to diff against), while the output key is
 * ALWAYS written, since outputs have no equivalent partial-read risk. */
static void save_published_set(const ats_cleanup_set_t *set, bool include_zone_area)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("ats", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cleanup: nvs_open(rw) failed: %s -- published-set not saved, next "
                      "discovery re-diffs against the stale set (self-correcting, just delayed)",
                 esp_err_to_name(err));
        return;
    }
    bool ok = true;
    if (include_zone_area) {
        ok &= (nvs_set_blob(h, "ha_pub_zones", set->zone_bits, sizeof(set->zone_bits)) == ESP_OK);
        ok &= (nvs_set_blob(h, "ha_pub_areas", &set->area_bits, sizeof(set->area_bits)) == ESP_OK);
    }
    ok &= (nvs_set_blob(h, "ha_pub_outs", &set->output_bits, sizeof(set->output_bits)) == ESP_OK);
    if (ok) {
        esp_err_t commit_err = nvs_commit(h);
        if (commit_err != ESP_OK) {
            ESP_LOGE(TAG, "cleanup: nvs_commit failed: %s", esp_err_to_name(commit_err));
        }
    } else {
        ESP_LOGE(TAG, "cleanup: nvs_set_blob failed -- published-set not saved");
    }
    nvs_close(h);
}

/* Empty retained payload to every topic a zone/area that just fell out of
 * the model could have occupied -- discovery config(s), state, attributes,
 * bypass/state for a zone. Both HA component variants for an area (the design's
 * single source of truth): the cleanup path doesn't know which one was live
 * when this object was last published, so it deletes both, same as
 * publish_discovery()'s own delete-the-alternative-component rule. QoS 0,
 * same as every other intent -- a delete that's lost to a stalled broker is
 * corrected by the next discovery's diff, exactly like a lost state
 * publish is corrected by the next full-state republish. */
static void publish_empty_zone_entity(const char *discovery_prefix, uint16_t number)
{
    char topic[160];
    char object_id[24];
    snprintf(object_id, sizeof(object_id), "zone_%u", (unsigned)number);
    ats_mqtt_topic_ha_config(discovery_prefix, "binary_sensor", s_deps.device_id, object_id, topic, sizeof(topic));
    ats_mqtt_publish_raw(topic, "", true, ATS_MQTT_QOS_INTENT);

    char bypass_object_id[32];
    snprintf(bypass_object_id, sizeof(bypass_object_id), "zone_%u_bypass", (unsigned)number);
    ats_mqtt_topic_ha_config(discovery_prefix, "switch", s_deps.device_id, bypass_object_id, topic, sizeof(topic));
    ats_mqtt_publish_raw(topic, "", true, ATS_MQTT_QOS_INTENT);

    char alarm_object_id[32];
    snprintf(alarm_object_id, sizeof(alarm_object_id), "zone_%u_alarm", (unsigned)number);
    ats_mqtt_topic_ha_config(discovery_prefix, "binary_sensor", s_deps.device_id, alarm_object_id, topic, sizeof(topic));
    ats_mqtt_publish_raw(topic, "", true, ATS_MQTT_QOS_INTENT);

    char suffix[32];
    snprintf(suffix, sizeof(suffix), "zone/%u/state", (unsigned)number);
    ats_mqtt_publish(suffix, "", true, ATS_MQTT_QOS_INTENT);
    snprintf(suffix, sizeof(suffix), "zone/%u/attributes", (unsigned)number);
    ats_mqtt_publish(suffix, "", true, ATS_MQTT_QOS_INTENT);
    snprintf(suffix, sizeof(suffix), "zone/%u/bypass/state", (unsigned)number);
    ats_mqtt_publish(suffix, "", true, ATS_MQTT_QOS_INTENT);
    snprintf(suffix, sizeof(suffix), "zone/%u/alarm/state", (unsigned)number);
    ats_mqtt_publish(suffix, "", true, ATS_MQTT_QOS_INTENT);
    snprintf(suffix, sizeof(suffix), "zone/%u/availability", (unsigned)number);
    ats_mqtt_publish(suffix, "", true, ATS_MQTT_QOS_INTENT);
}

static void publish_empty_area_entity(const char *discovery_prefix, uint8_t number)
{
    char topic[160];
    char object_id[24];
    snprintf(object_id, sizeof(object_id), "area_%u", (unsigned)number);
    ats_mqtt_topic_ha_config(discovery_prefix, ats_mqtt_discovery_area_component(true), s_deps.device_id, object_id,
                              topic, sizeof(topic));
    ats_mqtt_publish_raw(topic, "", true, ATS_MQTT_QOS_INTENT);
    ats_mqtt_topic_ha_config(discovery_prefix, ats_mqtt_discovery_area_component(false), s_deps.device_id, object_id,
                              topic, sizeof(topic));
    ats_mqtt_publish_raw(topic, "", true, ATS_MQTT_QOS_INTENT);

    char suffix[32];
    snprintf(suffix, sizeof(suffix), "area/%u/state", (unsigned)number);
    ats_mqtt_publish(suffix, "", true, ATS_MQTT_QOS_INTENT);
    snprintf(suffix, sizeof(suffix), "area/%u/attributes", (unsigned)number);
    ats_mqtt_publish(suffix, "", true, ATS_MQTT_QOS_INTENT);
}

/* An output removed from the operator's configured list (app_config.h's
 * output_list) -- one discovery config (always "switch", outputs have no
 * second component to disambiguate the way areas do) plus its state topic. */
static void publish_empty_output_entity(const char *discovery_prefix, uint8_t number)
{
    char topic[160];
    char object_id[16];
    snprintf(object_id, sizeof(object_id), "output_%u", (unsigned)number);
    ats_mqtt_topic_ha_config(discovery_prefix, "switch", s_deps.device_id, object_id, topic, sizeof(topic));
    ats_mqtt_publish_raw(topic, "", true, ATS_MQTT_QOS_INTENT);

    char suffix[32];
    snprintf(suffix, sizeof(suffix), "output/%u/state", (unsigned)number);
    ats_mqtt_publish(suffix, "", true, ATS_MQTT_QOS_INTENT);
}

/* marked only from a panel discovery that just
 * reached READY (main.c's on_state_change()), never from an MQTT reconnect.
 * Builds the CURRENT object-id set from the model, loads the set persisted
 * from the LAST discovery, diffs them (mqtt_retained_cleanup.c's own
 * zero-count guard is what makes a partial-table-read reconnect safe here --
 * see that module's header comment), deletes whatever is stale, then
 * persists the new set. Skipping the zone/area save on a guard trip is
 * deliberate: the stale, still-correct set stays in NVS so the NEXT
 * genuinely-complete discovery diffs against it instead of against a set
 * poisoned by a partial read.
 *
 * Outputs (2026-09-03, closing a real gap that change shipped with) ride the same
 * mechanism but are NEVER subject to that guard -- config-driven
 * (app_config.h's output_list), not panel-discovered, so there is no
 * partial-read risk to guard against (ats_cleanup_diff()'s own doc comment).
 * Removing an output from the configured list, without this, left its
 * discovery config and retained state on the broker forever -- a ghost
 * switch in HA that no longer did anything. */
static void render_and_cleanup_retained(void)
{
    unsigned         zone_count, area_count, output_count;
    ats_cleanup_set_t new_set;
    ats_cleanup_set_clear(&new_set);

    if (xSemaphoreTake(s_deps.model_mutex, ATS_PUB_MODEL_TIMEOUT) != pdTRUE) {
        ESP_LOGW(TAG, "cleanup: model busy, skipping this pass (re-armed by the next discovery)");
        return;
    }
    const ats_panel_model_t *m = ats_panel_session_get_model(s_deps.session);
    zone_count = m->zone_count;
    area_count = m->area_count;
    for (unsigned i = 0; i < zone_count; i++) {
        ats_cleanup_set_mark_zone(&new_set, m->zones[i].number);
    }
    /* only areas in use belong in the published set, so disabling one
     * makes it stale and that change's diff removes its entities. `area_count` is
     * narrowed to the enabled count as well, NOT left at the model's total --
     * it is what ats_cleanup_diff()'s zero-count guard reads, and an operator
     * who disables every area must hit that guard for the same reason a
     * partial table read does. Deleting every area entity in the fleet
     * because of one bad config edit is the failure this guard exists for;
     * the cause differs, the consequence does not. */
    unsigned enabled_areas = 0;
    for (unsigned i = 0; i < area_count; i++) {
        if (m->areas[i].enabled) {
            ats_cleanup_set_mark_area(&new_set, m->areas[i].number);
            enabled_areas++;
        }
    }
    bool areas_all_disabled = (area_count > 0 && enabled_areas == 0);
    area_count = enabled_areas;
    output_count = m->output_count;
    for (unsigned i = 0; i < output_count; i++) {
        ats_cleanup_set_mark_output(&new_set, m->outputs[i].number);
    }
    xSemaphoreGive(s_deps.model_mutex);

    if (areas_all_disabled) {
        ESP_LOGW(TAG, "cleanup: every area is disabled in config -- refusing to diff "
                       "(this is the zero-count guard, not a partial table read)");
    }

    ats_cleanup_set_t old_set;
    load_published_set(&old_set);

    ats_cleanup_stale_t stale;
    const char         *skip_reason = NULL;
    bool zone_area_ok = ats_cleanup_diff(&old_set, &new_set, zone_count, area_count, &stale, &skip_reason);
    if (!zone_area_ok) {
        ESP_LOGW(TAG, "cleanup: zone/area diff skipped (%s) -- output cleanup still runs",
                 skip_reason ? skip_reason : "?");
    }

    if (stale.output_count > 0) {
        ESP_LOGI(TAG, "cleanup: removing %u stale output entit%s no longer in the configured list",
                 stale.output_count, stale.output_count == 1 ? "y" : "ies");
        for (unsigned i = 0; i < stale.output_count; i++) {
            publish_empty_output_entity(s_deps.cfg->ha_prefix, stale.output_numbers[i]);
        }
    }

    if (!zone_area_ok) {
        /* Outputs still need persisting even though zone/area doesn't --
         * see save_published_set()'s own doc comment. */
        save_published_set(&new_set, false);
        return;
    }

    if (stale.zone_count > 0 || stale.area_count > 0) {
        ESP_LOGI(TAG, "cleanup: removing %u stale zone entit%s and %u stale area entit%s no longer in the model",
                 stale.zone_count, stale.zone_count == 1 ? "y" : "ies", stale.area_count,
                 stale.area_count == 1 ? "y" : "ies");

        for (unsigned i = 0; i < stale.zone_count; i++) {
            publish_empty_zone_entity(s_deps.cfg->ha_prefix, stale.zone_numbers[i]);
        }
        for (unsigned i = 0; i < stale.area_count; i++) {
            publish_empty_area_entity(s_deps.cfg->ha_prefix, stale.area_numbers[i]);
        }
    }

    save_published_set(&new_set, true);
}

/* the design's staleness horizon has no event to hang off: "thirty minutes have
 * passed" is not something the panel or the broker tells us. Everything else
 * this task publishes is triggered by an event, a poll result or a reconnect,
 * so a zone crossing the horizon would otherwise keep its last payload until
 * something unrelated happened to touch it.
 *
 * Runs from the idle branch, throttled -- it walks at most 128 zones and marks
 * only those whose availability would now render differently, so a settled
 * installation does nothing at all after the first pass. Marks rather than
 * publishes: re-marking goes through the same coalescing bitmask as every
 * other intent, and render_and_publish_zone() stays the single place that
 * knows the topic shapes. */
#define ATS_PUB_STALE_SWEEP_MS 30000

static void staleness_sweep_if_due(void)
{
    static int64_t next_ms = 0;
    int64_t now = esp_timer_get_time() / 1000;
    if (now < next_ms) {
        return;
    }
    next_ms = now + ATS_PUB_STALE_SWEEP_MS;

    if (s_deps.session == NULL || s_deps.model_mutex == NULL || s_deps.cfg == NULL) {
        return;
    }
    if (xSemaphoreTake(s_deps.model_mutex, ATS_PUB_MODEL_TIMEOUT) != pdTRUE) {
        return; /* next sweep will catch it -- nothing here is urgent to the second */
    }
    uint16_t to_mark[ATS_MODEL_MAX_ZONES];
    unsigned n = 0;
    const ats_panel_model_t *m = ats_panel_session_get_model(s_deps.session);
    for (unsigned i = 0; i < m->zone_count && n < ATS_MODEL_MAX_ZONES; i++) {
        const ats_model_zone_t *z = &m->zones[i];
        int64_t age_s = (z->source == ATS_MODEL_SOURCE_NONE)
                            ? INT64_MAX
                            : (now - z->last_seen_ms) / 1000;
        bool stale_now = ats_zone_state_is_stale(z, s_deps.cfg->poll_zone_s, age_s);
        if (stale_now != z->published_stale) {
            /* Cast away const: this one bookkeeping bit is the publisher's,
             * not the panel's, and lives on the zone so the sweep stays O(1)
             * in state rather than keeping a parallel table keyed on zone
             * number -- which would inherit the 128-zone ceiling the alarm
             * latch was deliberately built to avoid. */
            ((ats_model_zone_t *)z)->published_stale = stale_now;
            to_mark[n++] = z->number;
        }
    }
    xSemaphoreGive(s_deps.model_mutex);

    for (unsigned i = 0; i < n; i++) {
        ats_mqtt_publisher_mark_zone(to_mark[i]);
    }
}

static void publisher_task(void *arg)
{
    (void)arg;
    for (;;) {
        ats_mqtt_publisher_work_t w = ats_mqtt_publisher_next_work();
        if (w.kind == ATS_MQTT_PUB_WORK_NONE) {
            /* Nothing pending -- wait to be woken by the next mark/enqueue
             * rather than busy-polling, with a bounded fallback wait so a
             * signal lost to a narrow race (given between the empty check
             * above and this wait) is never more than 200ms late. */
            xSemaphoreTake(s_pub_work_sem, pdMS_TO_TICKS(200));
            staleness_sweep_if_due();
            continue;
        }
        switch (w.kind) {
        case ATS_MQTT_PUB_WORK_MESSAGE:
            ats_mqtt_publish(w.message.topic_suffix, w.message.payload, w.message.retain,
                              ats_mqtt_publisher_qos_for_kind(w.kind));
            break;
        case ATS_MQTT_PUB_WORK_ZONE:
            render_and_publish_zone(w.zone_number);
            break;
        case ATS_MQTT_PUB_WORK_AREA:
            render_and_publish_area(w.area_number);
            break;
        case ATS_MQTT_PUB_WORK_FAULT:
            render_and_publish_fault(w.fault_index);
            break;
        case ATS_MQTT_PUB_WORK_FLAG:
            switch (w.flag) {
            case ATS_MQTT_PUB_FLAG_PANEL_STATE:
                render_and_publish_panel_state();
                break;
            case ATS_MQTT_PUB_FLAG_PANEL_INFO:
                render_and_publish_panel_info();
                break;
            case ATS_MQTT_PUB_FLAG_CLOCK_SKEW:
                render_and_publish_clock_skew();
                break;
            case ATS_MQTT_PUB_FLAG_NOTIFY_FAILURES:
                render_and_publish_notify_failures();
                break;
            case ATS_MQTT_PUB_FLAG_FULL_STATE:
                render_and_publish_full_state();
                break;
            case ATS_MQTT_PUB_FLAG_CLEANUP_RETAINED:
                render_and_cleanup_retained();
                break;
            case ATS_MQTT_PUB_FLAG_SUPPLY:
                render_and_publish_supply();
                break;
            }
            break;
        case ATS_MQTT_PUB_WORK_NONE:
        default:
            break;
        }
    }
}

void ats_mqtt_publisher_start(const ats_mqtt_publisher_deps_t *deps)
{
    s_deps = *deps;
    /* log the exact resource and restart rather than
     * run with a NULL semaphore (every mark/enqueue's ATS_PUB_SIGNAL() would
     * then silently no-op forever) or no task ever draining the work this
     * module accumulates. */
    s_pub_work_sem = xSemaphoreCreateBinary();
    if (!s_pub_work_sem) {
        ESP_LOGE(TAG, "out of memory creating s_pub_work_sem -- restarting");
        esp_restart();
    }
    if (xTaskCreate(publisher_task, "publisher", 6144, NULL, 5, NULL) != pdPASS) { /* */
        ESP_LOGE(TAG, "out of memory creating task 'publisher' -- restarting");
        esp_restart();
    }
}

#endif /* ESP_PLATFORM */
