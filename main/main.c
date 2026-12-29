#include <inttypes.h>
#include <string.h>

#include "app_config.h"
#include "ats_frame.h"
#include "ats_mqtt_client.h"
#include "mqtt_uri.h"
#include "ats_ota.h"
#include "ats_sntp.h"
#include "ats_uart.h"
#include "board_config.h"
#include "control_auth.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "event_vocab.h"
#include "fault_vocab.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "log_capture.h"
#include "mqtt_control.h"
#include "mqtt_publish.h"
#include "mqtt_publisher.h"
#include "mqtt_topics.h"
#include "net_manager.h"
#include "notify_http.h"
#include "notify_rules.h"
#include "notify_template.h"
#include "nvs_flash.h"
#include "panel_addr_scan.h"
#include "panel_session.h"
#include "passthrough.h"
#include "web_api.h"
#include "web_portal.h"
#include "web_server.h"
#include "web_state_classify.h"

static const char *TAG = "main";

static ats_panel_session_t s_session;
static ats_config_t        s_cfg;
static char                s_device_id[ATS_MQTT_DEVICE_ID_LEN];
static bool                s_mqtt_started;

#if CONFIG_ATS_ENABLE_CONTROL
/* Hands a parsed control command from the MQTT event task (where
 * on_mqtt_message() runs, per ats_mqtt_message_cb_t's own contract) to the
 * panel task, the only task allowed to touch s_session -- panel_control's
 * FIFO has no internal locking by design (panel_session.h's own note on
 * ats_panel_session_control_arm()). Depth 8 matches panel_control.h's own
 * ATS_CONTROL_QUEUE_LEN: no point buffering more here than the session
 * itself will ever hold at once. */
#define ATS_CONTROL_MSG_QUEUE_LEN 8
static QueueHandle_t s_control_msg_queue;
#endif

/* Last known clock-skew measurement, cached here for the web dashboard
 * (the design's "last-clock-sync timestamp") -- panel_clock's own result
 * callback (on_clock_result()) fires at most once per up to 24h, so
 * web_state_snapshot() needs somewhere to read it from between syncs.
 * mqtt_publisher.c keeps an independent copy of the same value for its own
 * republish-on-reconnect (ats_mqtt_publisher_set_clock_skew())
 * -- this one exists purely because the web/ and mqtt/ consumers are
 * decoupled from each other, same as everywhere else in this file. */
static bool    s_skew_known;
static int32_t s_skew_seconds;
static int64_t s_skew_synced_ms; /* esp_timer epoch, valid only when s_skew_known */

/* the model mutex, owned here (not model/, which stays portable and
 * lock-free by design). Created before panel_task starts; panel_task takes
 * it once per loop pass around the on_frame()/tick() calls below, the web
 * state provider takes it once per row copy or once for the whole
 * snapshot -- never held across a socket write either side. */
static SemaphoreHandle_t s_model_mux;

/* the "Poll now" button's coalescing flag -- set by the HTTP task
 * (web_api.c's api_poll_post_handler, through the state provider's
 * request_poll callback), consumed and cleared by panel_task on its next
 * loop pass. volatile, not a queue: repeated clicks must coalesce into one
 * poll, matching net_manager.c's own s_up/s_ap_active convention for a
 * flag shared between exactly two tasks with no critical section needed. */
static volatile bool s_poll_request;

/* "Run diagnosis now" / "Sync panel clock now" MQTT buttons -- "Panel
 * status" plan, 2026-08-28. Same coalescing-flag shape as s_poll_request:
 * set by the MQTT event task (handle_system_command()), consumed by
 * panel_task on its next loop pass. Neither needs s_model_mux -- both only
 * poke a due-time panel_task itself already owns exclusively
 * (ats_panel_session_diag_now()/clock_sync_now()'s own contract, same as
 * ats_panel_session_poll_now()). */
static volatile bool s_diag_request;
static volatile bool s_clock_sync_request;

/* Status page's "Clear latched alarms" button (the alarm-latch design) --
 * same coalescing-flag shape as s_poll_request just above (repeated clicks
 * collapse into one clear), but unlike poll_now() this one WRITES the model
 * (every zone's .alarm), so panel_task must take s_model_mux around
 * consuming it -- s_poll_request needs no such take, since
 * ats_panel_session_poll_now() only zeroes due-times panel_task itself
 * already owns exclusively. */
static volatile bool s_clear_latch_request;

/* Status page's per-area "Simulate alarm" test button -- carries the area
 * number from the HTTP task (web_api.c's api_test_alarm_post_handler,
 * through the state provider's request_test_alarm callback) to panel_task,
 * which is the only task allowed to read or write s_session's model
 * (the design's own reasoning; see publish_test_alarm_event()'s doc comment). A
 * queue, not a coalescing flag like s_poll_request above: unlike "poll now",
 * two clicks for two different areas must not collapse into one. Created
 * next to s_model_mux, before the web server starts, for the same reason
 * that one is -- the state provider's callback takes it unconditionally the
 * moment the very first HTTP request could reach it. Independent of
 * CONFIG_ATS_ENABLE_CONTROL: this never sends anything to the panel. */
#define ATS_TEST_ALARM_QUEUE_LEN 4
static QueueHandle_t s_test_alarm_queue;

/* the design's "Last event" block -- the most recent LIVE, IMPORTANT event
 * (same filter as /event/important), cached here because nothing
 * else in this file keeps one around; publish is fire-and-forget over
 * MQTT. Product vocabulary only, never a raw code. */
static struct {
    bool    known;
    char    name[32];
    int     area; /* 0 = none */
    int     zone; /* 0 = none */
    int     user; /* -1 = none */
    char    ts[32]; /* sized for the full width gcc's format-truncation check assumes, same as dispatch_notifications()'s own ts[32] */
} s_last_event;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* every xTaskCreate() in this file funnels through
 * here so the "log the exact resource, then esp_restart()" rule can't be
 * typed inconsistently at six call sites. xTaskCreate() only ever fails on
 * allocation (its task control block + stack), the same class of failure
 * xSemaphoreCreateMutex()/xQueueCreate() report by returning NULL -- there
 * is no partial-success case worth a softer response than a restart. */
static void check_task_created(const char *name, BaseType_t ok)
{
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "out of memory creating task '%s' -- restarting", name);
        esp_restart();
    }
}

static const char *state_name(ats_panel_state_t s)
{
    switch (s) {
    case ATS_PANEL_IDLE:      return "IDLE";
    case ATS_PANEL_WAKEUP:    return "WAKEUP";
    case ATS_PANEL_LOGIN:     return "LOGIN";
    case ATS_PANEL_UI_CONTROL: return "UI_CONTROL";
    case ATS_PANEL_NODE_TYPE: return "NODE_TYPE";
    case ATS_PANEL_VERSION:   return "VERSION";
    case ATS_PANEL_DISCOVERY: return "DISCOVERY";
    case ATS_PANEL_READY:     return "READY";
    case ATS_PANEL_BACKOFF:   return "BACKOFF";
    default:                  return "?";
    }
}

/* the design's verification method: log every discovered zone/area
 * so a real run's output can be compared against the keypad by eye. */
/* The two reporting-gate records read at the end of discovery
 * (panel_discovery.c's mode-A phases). These decide whether the panel ever
 * pushes a CMD 0x0F event to us: a panel with menu 29.6/29.7 (report
 * alarms / access events to computer) on NEE answers every request we make
 * and stays completely silent between them, which looks exactly like a
 * house where nothing is happening. Found 2026-08-15 after a live ATS3001
 * ran a healthy session -- keepalives ACKed, zone poll correct, clock
 * written -- for an hour without emitting one event, through an arm and
 * several walked zones.
 *
 * Raw bytes only, and only on a diagnostics build: no offset in either
 * record is confirmed yet (see panel_discovery.h). Toggling one option at
 * the keypad and rebooting is what turns this into a decode -- and once it
 * is one, the honest form of this is not a log line but a commissioning
 * warning on the dashboard, because an installer whose panel has these on
 * NEE gets a bridge that silently never reports anything. */
static void log_reporting_gates(void)
{
    const ats_panel_discovery_t *d = &s_session.discovery;

    if (d->comp_opts_len == 0) {
        ESP_LOGW(TAG, "reporting gates: panel did not answer the computer-connection read (menu 29)");
    }
    if (d->print_opts_len == 0) {
        ESP_LOGW(TAG, "reporting gates: panel did not answer the printer read (menu 30)");
    }
#if CONFIG_ATS_DEV_DIAGNOSTICS
    if (d->comp_opts_len) {
        ESP_LOGI(TAG, "reporting gates: computer-connection record (menu 29), %u bytes:", d->comp_opts_len);
        ESP_LOG_BUFFER_HEX_LEVEL(TAG, d->comp_opts, d->comp_opts_len, ESP_LOG_INFO);
    }
    if (d->print_opts_len) {
        ESP_LOGI(TAG, "reporting gates: printer record (menu 30), %u bytes:", d->print_opts_len);
        ESP_LOG_BUFFER_HEX_LEVEL(TAG, d->print_opts, d->print_opts_len, ESP_LOG_INFO);
    }
#endif
}

static void log_discovered_config(void)
{
    const ats_panel_model_t *m = ats_panel_session_get_model(&s_session);
    ESP_LOGI(TAG, "discovered %u zone(s), %u area(s), %u user(s)",
             m->zone_count, m->area_count, m->user_count);
    for (unsigned i = 0; i < m->zone_count; i++) {
        const ats_model_zone_t *z = &m->zones[i];
#if CONFIG_ATS_DEV_DIAGNOSTICS
        ESP_LOGI(TAG, "  zone %3u: %-32s type 0x%02X area_mask 0x%04X",
                 z->number, z->name, z->type, z->area_mask);
#else
        /* Tier 1: the zone-type enum and the
         * area-mask bit layout are both reverse-engineered protocol
         * facts, dropped from a production log the same as from MQTT. */
        ESP_LOGI(TAG, "  zone %3u: %s", z->number, z->name);
#endif
    }
    for (unsigned i = 0; i < m->area_count; i++) {
        const ats_model_area_t *a = &m->areas[i];
        ESP_LOGI(TAG, "  area %3u: %-32s", a->number, a->name);
    }
    for (unsigned i = 0; i < m->user_count; i++) {
        const ats_model_user_t *u = &m->users[i];
        ESP_LOGI(TAG, "  user %3u: %s", u->id, u->name);
    }
    /* The raw material for a word list -- docs/ZONE_NAMES.md. */
    const ats_panel_discovery_t *d = &s_session.discovery;
    for (unsigned i = 0; i < d->missing_count; i++) {
        const ats_disc_missing_t *miss = &d->missing[i];
        char words[32];
        size_t pos = 0;
        for (unsigned w = 0; w < miss->word_count; w++) {
            pos += (size_t)snprintf(words + pos, sizeof(words) - pos, " %u", (unsigned)miss->words[w]);
        }
        ESP_LOGI(TAG, "  %s %u: name uses word number(s)%s", miss->is_area ? "area" : "zone",
                 (unsigned)miss->number, words);
    }
    log_reporting_gates();
}

/* every retained zone/area/panel topic and every HA
 * discovery config used to be built and published right here, inline, on
 * whichever task noticed something changed -- panel_task for zone/area/
 * event traffic, esp-mqtt's own event task for the post-(re)connect full
 * state. That's what let a stalled broker block panel_task's own model-
 * mutex hold. All of that now lives in mqtt_publisher.c's
 * `publisher` task: this file only ever marks an intent
 * (ats_mqtt_publisher_mark_zone()/mark_area()/mark_flag()) or, for a
 * payload that can't be re-derived later, enqueues an already-rendered one
 * (ats_mqtt_publisher_enqueue_message()) -- both are word-sized/ring-copy
 * operations that never block and never touch the network. */

static void on_state_change(void *ctx, ats_panel_state_t old_state, ats_panel_state_t new_state)
{
    (void)ctx;
    ESP_LOGI(TAG, "panel session: %s -> %s", state_name(old_state), state_name(new_state));
    if (new_state == ATS_PANEL_READY) {
        log_discovered_config();
        ats_mqtt_publisher_mark_flag(ATS_MQTT_PUB_FLAG_FULL_STATE); /* covers panel/state too */
        /* once per completed panel discovery, never
         * from on_mqtt_connected()'s own full_state mark: a broker
         * reconnect doesn't mean the panel's model changed, so diffing
         * there would be wasted work at best and, if it ever raced a
         * genuinely stale NVS set, unnecessary deletes at worst. */
        ats_mqtt_publisher_mark_flag(ATS_MQTT_PUB_FLAG_CLEANUP_RETAINED);
    } else {
        /* Any other transition still moves panel/state -- e.g. BACKOFF
         * should read "disconnected" promptly, not linger on stale
         * "connected" until the next reconnect completes. new_state isn't
         * passed along: the publisher re-reads the session's CURRENT state
         * at render time, which is what a coalesced mark should do anyway
         * (the design's own model-mutex discipline, now applied here too). */
        ats_mqtt_publisher_mark_flag(ATS_MQTT_PUB_FLAG_PANEL_STATE);
    }
}

/* Resolves an event to a single area number for notify rule matching's area
 * filter, or -1 if none applies. Arm/disarm always carry an
 * explicit area (DATA4, params[2] -- the same field on_event()'s
 * area-armed/disarmed case already uses). A zone event only resolves one when the zone maps to
 * exactly one area (area_mask a single bit) -- a common-area or multi-area
 * zone leaves this ambiguous, and -1 (skip the area filter, matches
 * regardless) is the deliberate choice there: an unresolvable area errs
 * toward notifying, the opposite of the backlog rule's "err toward not
 * notifying", because a missed real alarm is worse than one
 * extra notification. */
static int resolve_event_area(const ats_decoded_event_t *ev, const ats_panel_model_t *m)
{
    if (ev->code == 0x000B || ev->code == 0x000C) { /* area-armed / area-disarmed */
        return ev->params[2];
    }
    if (ev->code == 0x0000 || ev->code == 0x0002) { /* zone-in-alarm / zone-alarm-restored -- also
                                                       * how the status page's "Simulate alarm" test
                                                       * button resolves an area, since it rides this
                                                       * same real code (publish_test_alarm_event()) */
        const ats_model_zone_t *z = ats_model_find_zone((ats_panel_model_t *)m, ev->params[0]);
        if (z && z->area_mask != 0 && (z->area_mask & (z->area_mask - 1)) == 0) {
            for (int a = 1; a <= 16; a++) {
                if (z->area_mask & (1u << (a - 1))) {
                    return a;
                }
            }
        }
    }
    return -1;
}

/* Matches `ev` against every configured rule and enqueues a rendered
 * delivery for each hit. Template variables are computed
 * once regardless of how many rules match -- cheap (a handful of snprintf
 * calls and up to three model lookups) next to the cost of even one HTTP
 * delivery, so there is no reason to special-case the zero-rules or
 * zero-match case beyond the early return below. */
static void dispatch_notifications(const ats_decoded_event_t *ev)
{
    uint8_t rule_count;
    const ats_notify_rule_t *rules = ats_notify_rules_get_all(&rule_count);
    if (rule_count == 0) {
        return;
    }

    const ats_panel_model_t *m = ats_panel_session_get_model(&s_session);
    int area_number = resolve_event_area(ev, m);

    /* ts/area_s/area_id sized for the full width gcc's format-truncation
     * check assumes (uint16_t year up to 5 digits, `int area_number` up to
     * 11), not the realistic value range -- generous rather than fighting
     * the analysis with casts. */
    char ts[32], area_s[16], area_id[24], zone_s[8], zone_id[16], user_s[8], user_id_s[16];
    snprintf(ts, sizeof(ts), "%04u-%02u-%02uT%02u:%02u:%02u", ev->timestamp.year, ev->timestamp.month,
             ev->timestamp.day, ev->timestamp.hour, ev->timestamp.minute, ev->timestamp.second);

    ats_notify_template_vars_t vars;
    memset(&vars, 0, sizeof(vars));
    vars.device_id = s_device_id;
    vars.device_name = s_cfg.dev_name;
    vars.panel_firmware = s_session.version_str;
    vars.ts = ts;
    vars.ts_epoch = ""; /* no wall-clock epoch conversion exists yet -- ats_datetime.c decodes to calendar fields only */
    /* Product vocabulary (event_vocab.h), not the vendor-internal ev->name
     * or a numeric code, {{event_code}}/{{raw}} are
     * gone from the template variable set entirely as of this step. */
    vars.event_name = ats_event_vocab_name(ev->code);
    vars.event_class = ats_mqtt_event_class(ev->code);

    if (area_number >= 0) {
        snprintf(area_s, sizeof(area_s), "%d", area_number);
        snprintf(area_id, sizeof(area_id), "area_%d", area_number);
        vars.area = area_s;
        vars.area_id = area_id;
        const ats_model_area_t *a = ats_model_find_area((ats_panel_model_t *)m, (uint8_t)area_number);
        vars.area_name = a ? a->name : "";
    }
    if (ev->code == 0x0000 || ev->code == 0x0002) {
        snprintf(zone_s, sizeof(zone_s), "%u", (unsigned)ev->params[0]);
        snprintf(zone_id, sizeof(zone_id), "zone_%u", (unsigned)ev->params[0]);
        vars.zone = zone_s;
        vars.zone_id = zone_id;
        const ats_model_zone_t *z = ats_model_find_zone((ats_panel_model_t *)m, ev->params[0]);
        vars.zone_name = z ? z->name : "";
    }
    if (ev->code == 0x000B || ev->code == 0x000C || ev->code == 0x0008) {
        uint16_t user = ev->params[3]; /* DATA5, same field for arm/disarm/code-entered -- mqtt_publish.c's kEventFieldMap */
        snprintf(user_s, sizeof(user_s), "%u", (unsigned)user);
        snprintf(user_id_s, sizeof(user_id_s), "user_%u", (unsigned)user);
        vars.user = user_s;
        vars.user_id = user_id_s;
        const ats_model_user_t *u = ats_model_find_user((ats_panel_model_t *)m, user);
        vars.user_name = u ? u->name : "";
    }

    for (uint8_t i = 0; i < rule_count; i++) {
        if (!ats_notify_rule_matches(&rules[i], ev->code, ev->is_live, area_number)) {
            continue;
        }
        ats_notify_delivery_t d;
        memset(&d, 0, sizeof(d));
        strlcpy(d.rule_name, rules[i].name, sizeof(d.rule_name));
        /* URL substitution always URL-encodes -- a URL is a URL regardless
         * of what Content-Type the body behind it uses (notify_template.h). */
        ats_notify_template_render(rules[i].url, &vars, ATS_NOTIFY_ESCAPE_URL, d.url, sizeof(d.url));
        strlcpy(d.method, rules[i].method, sizeof(d.method));
        d.auth_type = rules[i].auth_type;
        strlcpy(d.auth_token, rules[i].auth_token, sizeof(d.auth_token));
        strlcpy(d.auth_user, rules[i].auth_user, sizeof(d.auth_user));
        strlcpy(d.auth_pass, rules[i].auth_pass, sizeof(d.auth_pass));
        strlcpy(d.auth_header_name, rules[i].auth_header_name, sizeof(d.auth_header_name));
        d.body_type = rules[i].body_type;
        ats_notify_template_render(rules[i].body, &vars,
            rules[i].body_type == ATS_NOTIFY_BODY_FORM ? ATS_NOTIFY_ESCAPE_URL : ATS_NOTIFY_ESCAPE_JSON,
            d.body, sizeof(d.body));
        d.retry_count = rules[i].retry_count;
        d.retry_backoff_ms = rules[i].retry_backoff_ms;
        ats_notify_http_enqueue(&d);
    }
}

static void on_notify_failure(uint32_t failure_count, const char *last_error, void *ctx)
{
    (void)ctx;
    /* notify/failures is a flag, not a message -- a
     * running counter, safe to coalesce/re-render at publish time, unlike
     * event/alarm below. The JSON payload itself is built by mqtt_publisher.c's
     * render_and_publish_notify_failures() from this cached value. */
    ats_mqtt_publisher_set_notify_failure(failure_count, last_error);
}

/* the design's verification method, now also the live MQTT path:
 * every decoded event (backlog included, `live` field says which)
 * goes to the /event topic; only a *live* alarm-class one also goes
 * to /alarm; and a live event that changed a known zone/area's state
 * (the same DATA1 codes panel_events.c itself applies to the model)
 * republishes that entity's state/attributes immediately, rather than
 * waiting for the next poll. the design's 0x96/0x97 zone change-of-state is
 * the one exception to the first two: it republishes zone state exactly
 * like any other state-changing code, but never reaches /event, /alarm,
 * /event/important or notify. */
/* Marks a zone for MQTT republish, and every area it belongs to.
 *
 * The areas are not optional: a zone's alarm propagates up its area_mask in
 * the model (ats_model_set_zone_alarm), so republishing only the zone leaves
 * Home Assistant with a stale area. That is what kept `triggered` invisible
 * even once the propagation existed -- 0x0000 carries a zone field and no
 * area field, so the field map marked only the zone.
 *
 * Unconditional rather than restricted to the alarm codes on purpose: a list
 * of "codes that affect an area" is exactly the kind of second list that has
 * already cost this project real behaviour twice today. The publisher
 * coalesces marks into a bitmask drained by its own task, so re-marking an
 * area whose payload has not changed costs one retained republish at most --
 * the poll already does the same on every sweep. */
static void mark_zone_and_its_areas(const ats_panel_model_t *m, const ats_model_zone_t *z)
{
    ats_mqtt_publisher_mark_zone(z->number);
    for (unsigned i = 0; i < m->area_count; i++) {
        uint8_t n = m->areas[i].number;
        if (n >= 1 && n <= 16 && (z->area_mask & (uint16_t)(1u << (n - 1))) != 0) {
            ats_mqtt_publisher_mark_area(n);
        }
    }
}

static void on_event(void *ctx, const ats_decoded_event_t *ev)
{
    (void)ctx;

    /* 0x96/0x97 (zone change-of-state, print-unseals only) are state
     * transport, not customer events. The
     * zone's own open/closed entity state (below) already carries this
     * information; publishing it again on /event, /alarm, /event/important
     * or through notify would be noise on the customer interface (or, for
     * a backlog burst on reconnect from a busy PIR, minutes of it). Suppress
     * from all four in both the live and backlog paths -- only the
     * model/zone-state update below still applies to these codes. */
    bool is_zone_state_transport = (ev->code == 0x0096 || ev->code == 0x0097);

#if CONFIG_ATS_DEV_DIAGNOSTICS
    ESP_LOGI(TAG, "event %s %04u-%02u-%02u %02u:%02u:%02u code=0x%04X (%s) "
                  "data=%02X %02X %02X %02X %02X %02X %02X",
             ev->is_live ? "live   " : "backlog",
             ev->timestamp.year, ev->timestamp.month, ev->timestamp.day,
             ev->timestamp.hour, ev->timestamp.minute, ev->timestamp.second,
             ev->code, ats_event_vocab_name(ev->code),
             ev->params[0], ev->params[1], ev->params[2], ev->params[3],
             ev->params[4], ev->params[5], ev->params[6]);
#else
    /* a production log shows the product-vocabulary
     * event name, never the internal DATA1 code or the raw DATA bytes.
     * 0x96/0x97 have no curated vocab entry (they're suppressed from every
     * customer-facing surface below, so one was never given a product name)
     * and would otherwise flood this line with the generic "other" fallback
     * every time a print-unseals zone moves -- skip them here too. */
    if (!is_zone_state_transport) {
        ESP_LOGI(TAG, "event %s %04u-%02u-%02u %02u:%02u:%02u %s",
                 ev->is_live ? "live   " : "backlog",
                 ev->timestamp.year, ev->timestamp.month, ev->timestamp.day,
                 ev->timestamp.hour, ev->timestamp.minute, ev->timestamp.second,
                 ats_event_vocab_name(ev->code));
    }
#endif

    const ats_panel_model_t *m = ats_panel_session_get_model(&s_session);

    if (!is_zone_state_transport) {
        /* event/alarm/event-important aren't re-derivable from the model
         * later, so they're MESSAGES, not intents -- built
         * here, while the model is cheaply readable under panel_task's own
         * mutex hold, then handed to the publisher's ring as an already-
         * rendered payload rather than published inline. */
        char payload[512];
        ats_mqtt_event_payload(ev, m, payload, sizeof(payload));
        ats_mqtt_publisher_enqueue_message("event", payload, false);

        if (ev->is_live && strcmp(ats_mqtt_event_class(ev->code), "alarm") == 0) {
            ats_mqtt_publisher_enqueue_message("alarm", payload, false);
        }

        /* the important-events log. Same JSON as
         * /event, live events only -- a backlog burst on reconnect must never
         * replay old alarms into HA's logbook, same rule as everywhere else.
 * Two topics, not one: the non-retained one is what the event
         * entity subscribes to (a retained one would replay on every HA
         * restart, injecting a phantom alarm with a fresh timestamp); the
         * retained one exists solely so the dashboard sensor survives a
         * restart instead of reading "unknown" for days. */
        if (ev->is_live && ats_event_vocab_is_important(ev->code)) {
            ats_mqtt_publisher_enqueue_message("event/important", payload, false);
            ats_mqtt_publisher_enqueue_message("event/important/last", payload, true);

            /* the design's "Last event" block (home/status pages) -- same
             * filter as the topics above, product vocabulary only.
             * Written here under panel_task's own model-mutex hold
             * (panel_task wraps the whole on_frame() call that reaches
             * this), read the same way by the web state provider's
             * snapshot() below -- no separate lock needed for this struct. */
            s_last_event.known = true;
            strlcpy(s_last_event.name, ats_event_vocab_name(ev->code), sizeof(s_last_event.name));
            s_last_event.area = 0;
            s_last_event.zone = 0;
            s_last_event.user = -1;
            if (ev->code == 0x000B || ev->code == 0x000C) { /* area-armed / area-disarmed */
                s_last_event.area = ev->params[2];
            } else if (ev->code == 0x0000 || ev->code == 0x0002) { /* zone-in-alarm / zone-alarm-restored --
                                                                      * also the status page's test button, which
                                                                      * rides this same real code */
                s_last_event.zone = ev->params[0];
                const ats_model_zone_t *z = ats_model_find_zone((ats_panel_model_t *)m, ev->params[0]);
                if (z && z->area_mask != 0 && (z->area_mask & (z->area_mask - 1)) == 0) {
                    for (int a = 1; a <= 16; a++) {
                        if (z->area_mask & (1u << (a - 1))) {
                            s_last_event.area = a;
                            break;
                        }
                    }
                }
            }
            if (ev->code == 0x000B || ev->code == 0x000C || ev->code == 0x0008) {
                s_last_event.user = ev->params[3];
            }
            snprintf(s_last_event.ts, sizeof(s_last_event.ts), "%04u-%02u-%02uT%02u:%02u:%02u",
                     ev->timestamp.year, ev->timestamp.month, ev->timestamp.day, ev->timestamp.hour,
                     ev->timestamp.minute, ev->timestamp.second);
        }

        dispatch_notifications(ev); /* checks rule.live_only itself -- backlog events can still match an explicit live_only=false rule */
    }

    if (!ev->is_live) {
        /* Backlog never touches per-entity state, EXCEPT the
         * alarm latch: panel_events.c's apply_backlog_to_model() has just
         * applied 0x00/0x02 to the model (the alarm-latch design), so
         * the retained zone topics must be re-rendered or HA keeps showing
         * the pre-reconnect value forever. */
        if (ev->code == 0x0000 || ev->code == 0x0002) {
            const ats_model_zone_t *z = ats_model_find_zone((ats_panel_model_t *)m, ev->params[0]);
            if (z) {
                mark_zone_and_its_areas(m, z);
            }
        }
        return; /* backlog never touches per-entity state */
    }
    /* Device faults (mains/battery/fuse/tamper/offline) -- "Panel status"
     * plan, 2026-08-28. Same "one source of truth" reasoning as the
     * zone/area field map just below, but a genuinely separate table
     * (fault_vocab.h): a fault's key is (family, subject), not a zone/area/
     * user index into ev->params, so it doesn't fit kEventFieldMap's shape.
     * panel_events.c's apply_event_to_model() (only ever called for LIVE
     * events, same as this whole branch) has already created/updated the
     * model row by the time this runs -- this just looks it up and marks it
     * for MQTT republish. A fault code carries no zone/area field-map entry
     * at all, so this returns rather than falling through to it. */
    ats_fault_family_t fault_family;
    bool fault_is_restore;
    if (ats_fault_vocab_lookup(ev->code, &fault_family, &fault_is_restore)) {
        ats_panel_model_t *mm = (ats_panel_model_t *)m;
        ats_model_fault_t *f = ats_model_find_fault(mm, fault_family, ev->params[2]);
        if (f) {
            ats_mqtt_publisher_mark_fault((unsigned)(f - mm->faults));
        }
        return;
    }

    /* Which entity an event touches comes from ONE place -- mqtt_publish.c's
     * confirmed field map, the same table that fills in `/event`'s zone/area
     * fields. This used to be a second switch over the same codes, and on
     * 2026-08-27 that cost real behaviour: five arm/disarm codes, burglar-
     * cancel and the zone fault pair were taught to the model and not to this
     * list, so an area disarmed *during an alarm* updated internally and never
     * reached Home Assistant. Adding a code to the map now does both. */
    int zone_idx = -1, area_idx = -1;
    if (!ats_mqtt_event_field_indices(ev->code, &zone_idx, &area_idx)) {
        return;
    }
    if (zone_idx >= 0) {
        const ats_model_zone_t *z = ats_model_find_zone((ats_panel_model_t *)m, ev->params[zone_idx]);
        if (z) {
            mark_zone_and_its_areas(m, z);
        }
    }
    if (area_idx >= 0) {
        const ats_model_area_t *a = ats_model_find_area((ats_panel_model_t *)m, ev->params[area_idx]);
        if (a) {
            ats_mqtt_publisher_mark_area(a->number);
        }
    }
}

/* Status page's per-area "Simulate alarm" test button -- fires a REAL
 * zone-in-alarm event (0x0000, the same code and product name -- "zone_alarm"
 * -- a genuine intrusion uses) for a zone belonging to the chosen area,
 * through exactly the same pipeline a real one would use (this literally IS
 * on_event(), called with a fabricated event) so control/HA/notification
 * wiring can be verified without tripping a real detector: /event, /alarm,
 * /event/important + the "Last event" block, and every matching notify rule
 * (dispatch_notifications() doesn't know or care that the event didn't come
 * from the panel). Earlier revisions of this button rode a synthetic
 * device-origin code (0xF002/test_alarm) instead of a real one -- riding the
 * real code is what makes the zone's own model state (and its retained MQTT
 * zone/alarm attribute) actually flip too, not just the transient event
 * topics, so the test exercises the full path a real alarm would, not a
 * subset of it. `device_origin`/`ts_source:"device"` is still set, so an
 * installer inspecting the payload can always tell a test from the real
 * thing.
 *
 * Picks the first zone (in model order) whose area_mask includes this area
 * -- any zone works, since only its number and area membership matter here,
 * never its type or name. Logs and does nothing if the area has no zones at
 * all (a configuration gap, not something this button can paper over).
 *
 * Takes s_model_mux around the zone lookup and the model mutation below,
 * same discipline as panel_task's own on_frame()/tick() call --
 * unlike publish_control_pin_event() below, this one writes the model, so
 * unlike that function's read-only case it cannot skip the mutex just
 * because panel_task is the only caller. Called exclusively from
 * panel_task's own loop (via the s_test_alarm_queue drain); the HTTP task
 * only ever posts an area *number* onto that queue, never touches s_session
 * itself. Never touches the panel or panel_control's queue -- pure
 * publish. */
static void publish_test_alarm_event(uint8_t area_number)
{
    xSemaphoreTake(s_model_mux, portMAX_DELAY);
    ats_panel_model_t *m = (ats_panel_model_t *)ats_panel_session_get_model(&s_session);
    const ats_model_zone_t *zone = NULL;
    for (unsigned i = 0; i < m->zone_count; i++) {
        if (m->zones[i].area_mask & (1u << (area_number - 1))) {
            zone = &m->zones[i];
            break;
        }
    }
    if (!zone) {
        xSemaphoreGive(s_model_mux);
        ESP_LOGW(TAG, "test alarm: area %u has no zones -- nothing to simulate", (unsigned)area_number);
        return;
    }

    uint16_t zone_number = zone->number;
    ats_model_set_zone_alarm(m, zone_number, true, now_ms()); /* apply_event_to_model()'s own
                                                                * mutation for a real 0x0000
                                                                * (panel_events.c) -- on_event()
                                                                * alone never touches the model */
    xSemaphoreGive(s_model_mux);

    ats_decoded_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.code = 0x0000; /* zone-in-alarm -- event_vocab.c: "zone_alarm", class "alarm" */
    ev.is_live = true;
    ev.device_origin = true;
    ev.params[0] = zone_number; /* mqtt_publish.c's kEventFieldMap: zone_idx = 0 for this code */
    ats_sntp_get_local_now(NULL, &ev.timestamp);
    on_event(NULL, &ev);
}

/* the design's verification method, now also the polled MQTT path:
 * every zone/area status this module actually applies republishes that
 * entity's state/attributes -- covers both the once-per-session seed and
 * any periodic re-poll, the latter only publishing on genuine
 * change would need the model to report "did this actually change" back
 * to the caller, which it doesn't yet; harmless today since periodic
 * polling is off by default and the seed publishing every zone once is
 * exactly the wanted behaviour. */
static void on_poll_result(void *ctx, ats_poll_kind_t kind, uint16_t number, uint8_t status_byte)
{
    (void)ctx;
    if (kind == ATS_POLL_KIND_OUTPUT) {
        const ats_model_output_t *o = ats_model_find_output(
            (ats_panel_model_t *)ats_panel_session_get_model(&s_session), (uint8_t)number);
#if CONFIG_ATS_DEV_DIAGNOSTICS
        ESP_LOGI(TAG, "poll: output %3u status 0x%02X", number, status_byte);
#else
        (void)status_byte;
        ESP_LOGI(TAG, "poll: output %3u %s", number, o ? (o->active ? "ON" : "OFF") : "unknown");
#endif
        if (o) {
            /* No mark/coalesce ring for outputs (unlike mark_zone/mark_area) --
             * a poll cycle touches at most ATS_MODEL_MAX_OUTPUTS (32) entries,
             * far below what that machinery exists to batch, so publishing
             * directly here is simpler and just as correct. */
            char suffix[32];
            snprintf(suffix, sizeof(suffix), "output/%u/state", (unsigned)o->number);
            ats_mqtt_publisher_enqueue_message(suffix, o->active ? "ON" : "OFF", true);
        }
        return;
    }
    if (kind == ATS_POLL_KIND_ZONE) {
        const ats_model_zone_t *z = ats_model_find_zone(
            (ats_panel_model_t *)ats_panel_session_get_model(&s_session), number);
#if CONFIG_ATS_DEV_DIAGNOSTICS
        ESP_LOGI(TAG, "poll: zone %3u status 0x%02X", number, status_byte);
#else
        (void)status_byte; /* the model (z->open, already applied before this callback fires) is the decoded source of truth, no raw status byte in a production log */
        /* The latch is called out because the poll is now its recovery path:
 * on a default `print-unseals`-off zone a
         * real alarm moves nothing else, so "closed" alone would read as a
         * quiet building. Decoded state, not a raw byte. */
        ESP_LOGI(TAG, "poll: zone %3u %s%s", number,
                 z ? (z->open ? "open" : "closed") : "unknown",
                 (z && z->alarm) ? " ALARM" : "");
#endif
        if (z) {
            ats_mqtt_publisher_mark_zone(z->number);
        }
    } else {
        const ats_model_area_t *a = ats_model_find_area(
            (ats_panel_model_t *)ats_panel_session_get_model(&s_session), number);
#if CONFIG_ATS_DEV_DIAGNOSTICS
        /* All four confirmed bits, decoded straight from the wire byte rather
         * than from the model, because this line's job on a diagnostics build
         * is to say what the panel sent. bit 7 armed,
         * bit 3 exit-time, bit 2 inhibited-zones, bit 1 active-zones, bit 0 an
         * outstanding alarm (Partially confirmed -- shown here precisely
         * because the open experiments on it are read off this line). */
        ESP_LOGI(TAG, "poll: area %3u status 0x%02X (armed=%d exit=%d inhib=%d zones=%d alarm=%d)",
                 number, status_byte,
                 (status_byte & 0x80) != 0, (status_byte & 0x08) != 0,
                 (status_byte & 0x04) != 0, (status_byte & 0x02) != 0,
                 (status_byte & 0x01) != 0);
#else
        (void)status_byte;
        /* `arming` is called out for the same reason the zone line calls out
         * ALARM: it is a distinct state that "armed" would hide, and
         * on a shipping build this line is the only way to tell an exit delay
         * in progress from a settled arm -- which is exactly what the design notes
         *  are reading. Decoded state, not a raw byte. */
        ESP_LOGI(TAG, "poll: area %3u %s", number,
                 a ? (a->armed ? (a->exit_time ? "arming" : "armed") : "disarmed") : "unknown");
#endif
        if (a) {
            ats_mqtt_publisher_mark_area(a->number);
        }
    }
}

/* the design notes' verification method ("Panel
 * clock matches NTP within 2s after sync") -- logs the exact local time
 * written on every attempt, success or final give-up, so a live run can be
 * eyeballed against `date` / the panel's own keypad clock. Also publishes
 * the measured drift as a retained MQTT sensor value, independent of
 * whether the write itself succeeded -- the read that measures skew
 * happens before the write, so a failed write doesn't invalidate a
 * successful measurement. */
static void on_clock_result(void *ctx, bool ok, const ats_datetime_t *written, bool skew_known, int32_t skew_seconds)
{
    (void)ctx;
    if (ok) {
        ESP_LOGI(TAG, "clock sync: wrote %04u-%02u-%02u %02u:%02u:%02u to the panel",
                 written->year, written->month, written->day,
                 written->hour, written->minute, written->second);
    } else {
        ESP_LOGW(TAG, "clock sync: gave up after 3 unanswered attempts (will retry in 24h)");
    }

    if (skew_known) {
        ESP_LOGI(TAG, "clock sync: panel was %" PRId32 "s %s wall-clock time before this sync",
                 skew_seconds < 0 ? -skew_seconds : skew_seconds, skew_seconds < 0 ? "behind" : "ahead of");
        s_skew_known = true;
        s_skew_seconds = skew_seconds;
        s_skew_synced_ms = now_ms(); /* the design's "last-clock-sync timestamp" -- web dashboard only, mqtt_publisher.c keeps its own copy for the MQTT topic */
        ats_mqtt_publisher_set_clock_skew(true, skew_seconds);
    } else {
        ESP_LOGW(TAG, "clock sync: could not read the panel's prior clock value -- skew unknown this cycle");
    }
}

/* Device families a present DGP/RAS device gets an "ensured" (create-if-
 * absent, active=false) fault entry for -- "Panel status" plan, 2026-08-28.
 * `ATS_FAULT_FAMILY_DGP_BATTERY_MISSING` is deliberately NOT here: it has a
 * confirmed poll-based decode now (byte 1 bit 0 of the
 * CMD 0x64/0x65 DGP status record, found 2026-08-28), so panel_diag.c's own
 * DGP_PRESENCE phase sets it directly and authoritatively -- by the time
 * this callback runs, that entry already holds the real value. Ensuring it
 * here too would be harmless (ensure_fault() no-ops on an entry that already
 * exists) but would misstate, in this comment, which path is the source of
 * truth for it.
 *
 * The hll_* families and ras_offline are deliberately excluded: hll has no
 * presence read at all (only ever learned from a live event), and
 * ras_offline's meaning is specifically "went offline after being seen",
 * which a presence snapshot cannot honestly assert either way for a device
 * this diagnosis run simply didn't hear from. */
static const ats_fault_family_t kDgpEnsureFamilies[] = {
    ATS_FAULT_FAMILY_DGP_MAINS, ATS_FAULT_FAMILY_DGP_BATTERY_LOW,
    ATS_FAULT_FAMILY_DGP_FUSE, ATS_FAULT_FAMILY_DGP_TAMPER,
};

/* Creates the (family, subject) fault entry if it doesn't exist yet, WITHOUT
 * touching `.active` if it already does -- a presence read runs
 * independently of the event stream, and a live fault event may have
 * already raised this exact entry before this diagnosis run completed;
 * overwriting `.active` here would silently clear a real, currently-active
 * fault. Only ever called with s_model_mux already held (on_diag_result()'s
 * own caller, panel_task, holds it around the whole on_frame()/tick() call
 * that reaches this, same as on_event()). */
static void ensure_fault(ats_panel_model_t *m, ats_fault_family_t family, uint8_t subject)
{
    if (ats_model_find_fault(m, family, subject) != NULL) {
        return; /* already known either way -- do not touch .active */
    }
    ats_model_set_fault(m, family, subject, false, now_ms());
    ats_model_fault_t *f = ats_model_find_fault(m, family, subject);
    if (f != NULL) {
        ats_mqtt_publisher_mark_fault((unsigned)(f - m->faults));
    }
}

/* panel_diag.c's own result callback, fired at the end of every diagnostics
 * run (the boot/reconnect seed, or an on-demand "Run diagnosis" button
 * press) -- "Panel status" plan, 2026-08-28. Runs under panel_task's own
 * model-mutex hold, same as on_clock_result()/on_event() above (panel_task
 * wraps the whole on_frame()/tick() call that reaches this), so it can
 * touch the model directly with no separate lock.
 *
 * Supply mV/mA and per-zone EOL are already IN the model -- panel_diag.c
 * writes them directly, same as panel_poll.c writes zone/area status. This
 * callback's own job is the data the model doesn't already carry: marking
 * `panel/supply` for republish, and ensuring a fault entity exists for
 * every DGP/RAS device the presence read found present, so HA shows "OK"
 * from the very first diagnosis run instead of "unknown" until the first
 * actual fault. */
static void on_diag_result(void *ctx, bool supply_ok, int32_t supply_mv, int32_t supply_ma,
                            const bool *dgp_present, unsigned dgp_count,
                            const bool *ras_present, unsigned ras_count)
{
    (void)ctx;
    if (supply_ok) {
        ESP_LOGI(TAG, "diagnosis: supply %" PRId32 " mV / %" PRId32 " mA (%s)", supply_mv, supply_ma,
                 supply_ma == 0 ? "on battery" : "on mains");
        ats_mqtt_publisher_mark_flag(ATS_MQTT_PUB_FLAG_SUPPLY);
    } else {
        ESP_LOGW(TAG, "diagnosis: supply/EOL read did not answer");
    }

    ats_panel_model_t *m = (ats_panel_model_t *)ats_panel_session_get_model(&s_session);
    unsigned dgp_present_count = 0, ras_present_count = 0;
    for (unsigned i = 0; i < dgp_count; i++) {
        if (!dgp_present[i]) {
            continue;
        }
        dgp_present_count++;
        for (unsigned f = 0; f < sizeof(kDgpEnsureFamilies) / sizeof(kDgpEnsureFamilies[0]); f++) {
            ensure_fault(m, kDgpEnsureFamilies[f], (uint8_t)(i + 1));
        }
    }
    for (unsigned i = 0; i < ras_count; i++) {
        if (!ras_present[i]) {
            continue;
        }
        ras_present_count++;
        ensure_fault(m, ATS_FAULT_FAMILY_RAS_TAMPER, (uint8_t)(i + 1));
    }
    ESP_LOGI(TAG, "diagnosis: %u DGP(s), %u RAS keypad(s) present", dgp_present_count, ras_present_count);
}


#if CONFIG_ATS_ENABLE_CONTROL
static const char *const kControlActionNames[] = { "none",  "arm",        "disarm",
                                                     "bypass", "unbypass", "output_set", "output_reset" };

static const char *control_action_name(ats_control_action_t action)
{
    return ((size_t)action < sizeof(kControlActionNames) / sizeof(kControlActionNames[0])) ? kControlActionNames[action]
                                                                                             : "?";
}

static void control_target_id(ats_control_action_t action, uint16_t number, char *out, size_t out_cap)
{
    const char *prefix = "area";
    if (action == ATS_CONTROL_BYPASS || action == ATS_CONTROL_UNBYPASS) {
        prefix = "zone";
    } else if (action == ATS_CONTROL_OUTPUT_SET || action == ATS_CONTROL_OUTPUT_RESET) {
        prefix = "output";
    }
    snprintf(out, out_cap, "%s_%u", prefix, (unsigned)number);
}

static ats_control_action_t mqtt_control_to_action(const ats_mqtt_control_msg_t *msg)
{
    if (msg->kind == ATS_MQTT_CONTROL_AREA_SET) {
        return msg->value ? ATS_CONTROL_ARM : ATS_CONTROL_DISARM;
    }
    if (msg->kind == ATS_MQTT_CONTROL_OUTPUT_SET) {
        return msg->value ? ATS_CONTROL_OUTPUT_SET : ATS_CONTROL_OUTPUT_RESET;
    }
    return msg->value ? ATS_CONTROL_BYPASS : ATS_CONTROL_UNBYPASS;
}

/* control/result -- retained, so the diagnostic sensor
 * has a state after an HA restart. Best-effort timestamp: a zeroed one
 * (before SNTP's first sync) is still a valid, if odd-looking, event --
 * same tolerance ats_panel_clock_now_cb_t callers already have. A MESSAGE,
 * not a flag: "the outcome of the last control command"
 * is a specific past event, not re-derivable from current state. `user` is
 * the name of the control_auth.h user who authorized this (or matched but
 * was refused, for not_permitted) -- NULL when no identity was established. */
static void publish_control_result(const char *action, const char *target_id, const char *result, const char *user)
{
    ats_datetime_t ts;
    memset(&ts, 0, sizeof(ts));
    ats_sntp_get_local_now(NULL, &ts);
    char payload[192];
    ats_mqtt_control_result_payload(&ts, action, target_id, result, user, payload, sizeof(payload));
    ats_mqtt_publisher_enqueue_message("control/result", payload, true);
}

/* Looks up a control user's name by index, bounds-checked -- shared by every
 * call site below so an out-of-range or "-1 = no identity" index (never
 * trusted blindly, even though every producer in this file is well-formed)
 * degrades to "no name" instead of an out-of-bounds read. */
static const char *control_user_name(int8_t idx)
{
    if (idx < 0 || (unsigned)idx >= ATS_CONTROL_MAX_USERS) {
        return NULL;
    }
    const char *name = s_cfg.control_users[idx].name;
    return name[0] != '\0' ? name : NULL;
}

/* Fires one of the three synthetic control-PIN codes (event_vocab.c) onto
 * the same /event + notify pipeline every panel-origin event uses
 *  -- deliberately a much smaller subset of on_event()'s own logic:
 * these never touch the model, are never backlog, and are class "access"
 * (not one of on_event()'s four "important" classes), so /event/important
 * and on_event()'s own model-mutation switch both never apply here. `user`
 * is NULL for bad_pin/locked_out (no identity established) and the matched
 * user's name for not_permitted. */
static void publish_control_pin_event(uint16_t code, const char *user)
{
    ats_decoded_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.code = code;
    ev.is_live = true;
    ev.device_origin = true;
    ev.control_user = user;
    ats_sntp_get_local_now(NULL, &ev.timestamp);

    const ats_panel_model_t *m = ats_panel_session_get_model(&s_session);
    char payload[512];
    ats_mqtt_event_payload(&ev, m, payload, sizeof(payload));
    ats_mqtt_publisher_enqueue_message("event", payload, false);
    dispatch_notifications(&ev);
}

/* Fired from panel_task (the only task allowed into s_session) for every
 * completed control request, success or final failure -- the PIN gate
 * (control_auth_verify(), in the drain loop below) already ran before this
 * request ever reached panel_control's queue, so by construction every
 * call here is either "accepted" (the panel ACK'd or NAK'd it) or "failed"
 * (rejected or timed out) -- never bad_pin/locked_out/not_permitted, which
 * publish immediately at reject time instead, without waiting on the
 * panel. The area/zone state itself doesn't need a direct republish here:
 * a successful arm/disarm produces the panel's own 0x0B/0x0C live event
 * shortly after, which the existing on_event() path
 * already republishes through -- exactly the same mechanism a keypad- or
 * Titan-triggered arm/disarm already goes through, confirmed live
 * 2026-08-14 (the project's step-7/9 write-up). Duplicating that here would
 * just be a second, racier publish of the same information. */
static void on_control_result(void *ctx, ats_control_action_t action, uint16_t target, bool ok, int8_t user_idx)
{
    (void)ctx;
    const char *name = control_action_name(action);
    const char *user = control_user_name(user_idx);
    if (ok) {
        ESP_LOGI(TAG, "control: %s %u succeeded (user: %s)", name, (unsigned)target, user ? user : "-");
    } else {
        ESP_LOGW(TAG, "control: %s %u failed (rejected or timed out) (user: %s)", name, (unsigned)target,
                 user ? user : "-");
    }
    char target_id[24];
    control_target_id(action, target, target_id, sizeof(target_id));
    publish_control_result(name, target_id, ok ? "accepted" : "failed", user);

    /* Output state topic -- an optimistic update through
     * the SAME classification path a real poll uses (ats_model_apply_output_status()'s
     * own doc comment), synthesizing the non-inverted byte for whichever
     * action succeeded. A subsequent poll (if poll_output_s is configured)
     * self-corrects this if the output turns out to be the inverted type.
     * Published on top of, not instead of, the generic control/result above
     * so a failure stays visible there too.
     *
     * NO xSemaphoreTake(s_model_mux) here -- unlike publish_test_alarm_event()
     * (drained from a separate queue outside the mutex), on_control_result()
     * fires SYNCHRONOUSLY from inside ats_panel_session_on_frame()/tick(),
     * both of which the panel_task main loop already calls with s_model_mux
     * held (this file's own "taken once per loop pass around the
     * on_frame()/tick() call" comment). Taking it again here is a
     * same-task, non-recursive-mutex self-deadlock -- confirmed live
     * 2026-09-02: the panel_task froze immediately after logging one
     * successful output_set, and nothing else (events, polls, keepalives)
     * ever ran again for the rest of that session. */
    if (ok && (action == ATS_CONTROL_OUTPUT_SET || action == ATS_CONTROL_OUTPUT_RESET)) {
        uint8_t synth_byte = (action == ATS_CONTROL_OUTPUT_SET) ? 0x01 : 0x00;
        ats_panel_model_t *m = (ats_panel_model_t *)ats_panel_session_get_model(&s_session);
        bool applied = ats_model_apply_output_status(m, (uint8_t)target, synth_byte, now_ms());
        bool active = applied ? ats_model_find_output(m, (uint8_t)target)->active : (synth_byte == 0x01);

        char suffix[32];
        snprintf(suffix, sizeof(suffix), "output/%u/state", (unsigned)target);
        ats_mqtt_publisher_enqueue_message(suffix, active ? "ON" : "OFF", true);
    }
}
#endif

/* "Run diagnosis now" / "Sync panel clock now" -- "Panel status" plan,
 * 2026-08-28. Deliberately handled here, unconditionally, rather than
 * through mqtt_control.h's ats_mqtt_control_parse()/s_control_msg_queue
 * pipeline just above: that path exists specifically for security actions
 * (arm/disarm/bypass) and is compiled out entirely when
 * !CONFIG_ATS_ENABLE_CONTROL, subscribes only when the runtime
 * control_enabled flag is also on, and runs every command through
 * control_auth's PIN gate. Neither button is security-sensitive -- a
 * diagnosis run is read-only-adjacent, and a clock write changes no
 * security state and grants no access (the reference HA integration's own
 * ATSSyncClockButton documents the same reasoning) -- so both must stay
 * reachable on every build/config, control feature on or off. Returns true
 * if `topic` matched one of the two system command topics (whether or not
 * the payload was the expected "PRESS" -- an unrecognised payload on a
 * topic we own is still "handled", not a message for the caller's control
 * parser to also try). */
static bool handle_system_command(const char *topic, size_t topic_len, const char *payload, size_t payload_len)
{
    char want[160];
    size_t n;

    n = ats_mqtt_topic_join(s_cfg.mqtt_base, s_device_id, "system/run_diagnosis/set", want, sizeof(want));
    if (topic_len == n && memcmp(topic, want, n) == 0) {
        if (payload_len == 5 && memcmp(payload, "PRESS", 5) == 0) {
            s_diag_request = true;
        }
        return true;
    }

    n = ats_mqtt_topic_join(s_cfg.mqtt_base, s_device_id, "system/sync_clock/set", want, sizeof(want));
    if (topic_len == n && memcmp(topic, want, n) == 0) {
        if (payload_len == 5 && memcmp(payload, "PRESS", 5) == 0) {
            s_clock_sync_request = true;
        }
        return true;
    }

    return false;
}

/* Fired from esp-mqtt's own event task (ats_mqtt_message_cb_t's contract),
 * NOT the panel task -- must not touch s_session directly. System commands
 * (above) are handled unconditionally; everything else parses via
 * mqtt_control.c and hands a recognized command to the panel task through
 * s_control_msg_queue, only when CONFIG_ATS_ENABLE_CONTROL is compiled in --
 * drops (with a log) anything that doesn't parse or that arrives while the
 * queue is already full, same "log and drop, never guess" discipline
 * mqtt_control.c's own parser follows for a malformed message. */
static void on_mqtt_message(void *ctx, const char *topic, size_t topic_len,
                             const char *payload, size_t payload_len)
{
    (void)ctx;
    if (handle_system_command(topic, topic_len, payload, payload_len)) {
        return;
    }
#if CONFIG_ATS_ENABLE_CONTROL
    ats_mqtt_control_msg_t msg;
    if (!ats_mqtt_control_parse(s_cfg.mqtt_base, s_device_id, topic, topic_len, payload, payload_len, &msg)) {
        ESP_LOGW(TAG, "control: unrecognized message on %.*s: %.*s",
                 (int)topic_len, topic, (int)payload_len, payload);
        return;
    }
    if (xQueueSend(s_control_msg_queue, &msg, 0) != pdTRUE) {
        ESP_LOGW(TAG, "control: message queue full, dropping a command");
    }
#else
    ESP_LOGW(TAG, "unrecognized message on %.*s", (int)topic_len, topic);
#endif
}

/* Fired from esp-mqtt's own event task, inside its run_event_loop() call --
 * which is itself running with esp-mqtt's API lock held.
 * ats_mqtt_subscribe() is cheap (a couple of small writes on an already-
 * connected socket, not a connect handshake) and stays here since
 * subscribing can only happen at connect time; every actual PUBLISH is
 * gone -- marking the flag is a word-sized write, so this function returns
 * to esp-mqtt almost immediately regardless of how busy the publisher's own
 * queue is. */
static void on_mqtt_connected(void *ctx)
{
    (void)ctx;
    /* "Panel status" plan: always subscribed, regardless of
     * CONFIG_ATS_ENABLE_CONTROL/control_enabled -- see
     * handle_system_command()'s own doc comment on why these two are never
     * gated behind the security-control feature. Resubscribing on every
     * (re)connect, same "a broker restart must not silently lose the
     * subscription" rule as the area/zone topics below. */
    {
        char topic[160];
        ats_mqtt_topic_join(s_cfg.mqtt_base, s_device_id, "system/run_diagnosis/set", topic, sizeof(topic));
        ats_mqtt_subscribe(topic);
        ats_mqtt_topic_join(s_cfg.mqtt_base, s_device_id, "system/sync_clock/set", topic, sizeof(topic));
        ats_mqtt_subscribe(topic);
    }
#if CONFIG_ATS_ENABLE_CONTROL
    if (s_cfg.control_enabled) {
        /* "Command topics are subscribed only when
         * both hold" -- CONFIG_ATS_ENABLE_CONTROL is this whole block's
         * own build-time gate, control_enabled is the runtime one checked
         * right here. Resubscribing on every (re)connect, not just the
         * first, matches every other "republish/resubscribe on reconnect"
         * pattern in this file -- a broker restart must not silently lose
         * the subscription. */
        char topic[160];
        ats_mqtt_topic_join(s_cfg.mqtt_base, s_device_id, "area/+/set", topic, sizeof(topic));
        ats_mqtt_subscribe(topic);
        ats_mqtt_topic_join(s_cfg.mqtt_base, s_device_id, "zone/+/bypass/set", topic, sizeof(topic));
        ats_mqtt_subscribe(topic);
    }
    if (s_cfg.control_output_enabled) {
        /* Output SET/RESET -- its OWN checkbox, deliberately
         * a separate `if` from control_enabled above, not merged into it (see
         * app_config.h's control_output_enabled comment: independent of the
         * PIN/control-user gate). */
        char topic[160];
        ats_mqtt_topic_join(s_cfg.mqtt_base, s_device_id, "output/+/set", topic, sizeof(topic));
        ats_mqtt_subscribe(topic);
    }
#endif
    ats_mqtt_publisher_mark_flag(ATS_MQTT_PUB_FLAG_FULL_STATE);
}

/* Computed here, not by app_main after ats_net_start() returns: the MAC is
 * only guaranteed valid once the WiFi driver has actually finished
 * initializing, which the up-callback firing already proves happened --
 * relying on app_main's next line running before that callback could (it's
 * async from the moment ats_net_start() returns) would be a real race, just
 * an unlikely one. Shared by on_net_up() and the passthrough boot branch's
 * own up-callback -- same computation, neither wants MQTT. */
static void compute_device_id(void)
{
    uint8_t mac[6];
    ats_net_get_mac(mac);
    ats_mqtt_format_device_id(mac, s_device_id, sizeof(s_device_id));
    ESP_LOGI(TAG, "device id: %s", s_device_id);
}

/* An empty cfg->hostname means "you decide" (app_config.c) -- resolve it here,
 * once, before either boot branch calls ats_net_set_identity(). It has to
 * happen this early because the DHCP hostname is read when the interface comes
 * up, which is why this uses ats_net_get_base_mac() (eFuse, valid now) rather
 * than compute_device_id()'s ats_net_get_mac() (WiFi driver, not up yet).
 *
 * Resolved into s_cfg, not into a local: every consumer -- the status page,
 * the settings form, /api/config -- then reports the name the device actually
 * answers to, with no second code path. It is persisted only if the user saves
 * a settings section, which is the right moment for it to become explicit. */
/* One boot at the shortened portal-fallback wait after a WiFi change, then
 * back to normal (net_manager.h). The flag is cleared and saved here rather
 * than after a successful association on purpose: this must be a
 * one-boot-only concession no matter how that boot ends, and clearing it from
 * a WiFi event callback would leave it set forever on the exact path it
 * exists for -- credentials that never associate at all. */
static void apply_wifi_recheck(void)
{
    if (!s_cfg.wifi_recheck) {
        return;
    }
    ats_net_set_portal_fallback_ms(ATS_NET_PORTAL_FALLBACK_FAST_MS);
    s_cfg.wifi_recheck = false;
    if (!ats_config_save(&s_cfg)) {
        ESP_LOGW(TAG, "could not clear wifi_recheck -- next boot will also use the short fallback");
    }
    ESP_LOGI(TAG, "WiFi credentials changed since last boot -- portal reopens after %d s if this fails",
             ATS_NET_PORTAL_FALLBACK_FAST_MS / 1000);
}

/* Builds the Ethernet static-addressing struct ats_net_start() takes from
 * the persisted config -- one small helper rather than repeating the same
 * four strlcpy() calls at both ats_net_start() call sites below. Safe to
 * call regardless of board: net_manager.c never reads this parameter at all
 * on a board without ATS_BOARD_HAS_ETHERNET. */
static ats_net_eth_cfg_t build_eth_cfg(void)
{
    ats_net_eth_cfg_t eth_cfg = {
        .use_dhcp = s_cfg.eth_dhcp,
    };
    strlcpy(eth_cfg.ip, s_cfg.eth_ip, sizeof(eth_cfg.ip));
    strlcpy(eth_cfg.netmask, s_cfg.eth_netmask, sizeof(eth_cfg.netmask));
    strlcpy(eth_cfg.gateway, s_cfg.eth_gateway, sizeof(eth_cfg.gateway));
    strlcpy(eth_cfg.dns, s_cfg.eth_dns, sizeof(eth_cfg.dns));
    return eth_cfg;
}

/* Fills in the two identities that have per-device defaults: the network name
 *  and the display name HA and the web pages show.
 *
 * Both are RAM-only defaults -- neither is written back to NVS. An operator
 * who sets a name gets theirs; one who never does gets something that is at
 * least distinct per unit, and no migration touches a configured device. */
static void resolve_identity(void)
{
    uint8_t mac[6];
    ats_net_get_base_mac(mac);
    char device_id[ATS_MQTT_DEVICE_ID_LEN];
    ats_mqtt_format_device_id(mac, device_id, sizeof(device_id));

    if (s_cfg.hostname[0] == '\0') {
        ats_hostname_default(device_id, s_cfg.hostname, sizeof(s_cfg.hostname));
        s_cfg.hostname_is_default = true;
        ESP_LOGI(TAG, "network name not set -- using per-device default '%s'", s_cfg.hostname);
    }

    /* Without a per-device suffix every unit called itself "ATS Connect", so
     * two bridges in one Home Assistant were indistinguishable in the device
     * list and the web pages inherited the same ambiguity.
     *
     * EMPTY IS THE ONLY TEST. This used to also treat a name equal to
     * ATS_CFG_DEV_NAME_DEFAULT as unset, which cannot distinguish an operator
     * who deliberately typed "ATS Connect" from one who never chose -- so
     * that one name silently reverted on every boot (2026-08-27).
     * The flag in ats_config_t replaces that comparison, and it works only
     * because ats_config_save() now refuses to write a defaulted name back:
     * a stored non-empty value therefore means somebody chose it. */
    if (s_cfg.dev_name[0] == '\0') {
        const char *suffix = strchr(device_id, '-');
        suffix = (suffix != NULL && suffix[1] != '\0') ? suffix + 1 : device_id;
        snprintf(s_cfg.dev_name, sizeof(s_cfg.dev_name), "%s %s", ATS_CFG_DEV_NAME_DEFAULT, suffix);
        s_cfg.dev_name_is_default = true;
        ESP_LOGI(TAG, "display name not set -- using per-device default '%s'", s_cfg.dev_name);
    }
}

static void on_net_up(void *ctx)
{
    (void)ctx;
    if (s_mqtt_started) {
        return; /* esp-mqtt reconnects itself on subsequent WiFi flaps -- start exactly once */
    }
    s_mqtt_started = true;

    compute_device_id();

    /* Independent of MQTT being configured -- clock sync
     *  needs SNTP whether or not a broker is set up yet. */
    ats_sntp_start();

    char mqtt_uri[ATS_MQTT_URI_MAX];
    if (!ats_mqtt_uri_build(s_cfg.mqtt_host, s_cfg.mqtt_port, s_cfg.mqtt_tls,
                            mqtt_uri, sizeof(mqtt_uri))) {
        /* Normal for a freshly-provisioned device: the setup wizard
         *  only collects WiFi + panel credentials,
         * not MQTT -- that's set later via the dashboard's MQTT section
         * and takes effect on the next reboot. Skipping the start call
         * avoids esp-mqtt's own confusing "Memory exhausted" /
         * "Client was not initialized" log lines, which are really just
         * esp_mqtt_client_set_uri() rejecting an empty URI. */
        ESP_LOGI(TAG, "no MQTT broker configured yet -- skipping MQTT (set one on the dashboard, then reboot)");
        return;
    }

    ats_mqtt_client_config_t mqtt_cfg = {
        .uri = mqtt_uri,
        .tls = s_cfg.mqtt_tls,
        .port = s_cfg.mqtt_port,
        .username = s_cfg.mqtt_user,
        .password = s_cfg.mqtt_pass,
        .base_topic = s_cfg.mqtt_base,
        .device_id = s_device_id,
    };
    ats_mqtt_client_set_connected_cb(on_mqtt_connected, NULL);
    /* "Panel status" plan: always installed now, not gated on
     * CONFIG_ATS_ENABLE_CONTROL -- on_mqtt_message() itself handles the two
     * always-available system commands unconditionally and only reaches the
     * control parser when that build option is compiled in (see its own doc
     * comment). */
    ats_mqtt_client_set_message_cb(on_mqtt_message, NULL);
    ats_mqtt_client_start(&mqtt_cfg);
}

/* web_api.c reports live status through this rather
 * than reaching into s_session/MQTT directly (web/ is generic, main.c owns
 * the actual panel session and MQTT client, same decoupling panel_session's
 * own callbacks use elsewhere in this file). */
static const char *web_status_panel_state(void *ctx)
{
    (void)ctx;
    return state_name(ats_panel_session_get_state(&s_session));
}
static bool web_status_panel_ready(void *ctx)
{
    (void)ctx;
    return ats_panel_session_get_state(&s_session) == ATS_PANEL_READY;
}
static unsigned web_status_zone_count(void *ctx)
{
    (void)ctx;
    return ats_panel_session_get_model(&s_session)->zone_count;
}
static unsigned web_status_area_count(void *ctx)
{
    (void)ctx;
    return ats_panel_session_get_model(&s_session)->area_count;
}
static const char *web_status_fw_version(void *ctx)
{
    (void)ctx;
    return s_session.version_str;
}
static bool web_status_mqtt_connected(void *ctx)
{
    (void)ctx;
    return ats_mqtt_is_connected();
}
static const char *web_status_device_id(void *ctx)
{
    (void)ctx;
    return s_device_id;
}

static ats_web_source_t map_model_source(ats_model_source_t s)
{
    switch (s) {
    case ATS_MODEL_SOURCE_EVENT: return ATS_WEB_SOURCE_EVENT;
    case ATS_MODEL_SOURCE_POLL:  return ATS_WEB_SOURCE_POLL;
    case ATS_MODEL_SOURCE_NONE:
    default:                     return ATS_WEB_SOURCE_NONE;
    }
}

/* the design's ats_web_state_provider_t -- main.c owns s_model_mux and
 * s_session, web_api.c stays free of any model/panel_session knowledge
 * (same decoupling the ats_web_status_provider_t callbacks above already
 * use). `i >= zone_count`/`area_count` is read WITHOUT the mutex, same
 * precedent the design notes itself sets ("aligned 32-bit scalars ... benign"); only
 * the multi-field row copy needs the lock. On a 200ms timeout the row is
 * still reported present (so the table doesn't silently truncate) but with
 * source NONE / age -1, which the classifier renders as "unknown" -- the
 * same as a zone that was genuinely never substantiated (the design notes rule 2). */
static bool web_state_zone_at(void *ctx, unsigned i, ats_web_zone_row_t *out)
{
    (void)ctx;
    const ats_panel_model_t *m = ats_panel_session_get_model(&s_session);
    if (i >= m->zone_count) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->age_s = -1;
    if (xSemaphoreTake(s_model_mux, pdMS_TO_TICKS(200)) != pdTRUE) {
        return true;
    }
    const ats_model_zone_t *z = &m->zones[i];
    out->number = z->number;
    strlcpy(out->name, z->name, sizeof(out->name));
    out->open = z->open;
    out->alarm = z->alarm;
    out->bypassed = z->bypassed;
    out->tamper = z->tamper;
    out->reports_changes = z->reports_changes;
    out->source = map_model_source(z->source);
    out->age_s = (z->source == ATS_MODEL_SOURCE_NONE) ? -1 : (now_ms() - z->last_seen_ms) / 1000;
    out->area_mask = z->area_mask;
    out->type = z->type;
    xSemaphoreGive(s_model_mux);
    return true;
}

static bool web_state_area_at(void *ctx, unsigned i, ats_web_area_row_t *out)
{
    (void)ctx;
    const ats_panel_model_t *m = ats_panel_session_get_model(&s_session);
    if (i >= m->area_count) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->age_s = -1;
    if (xSemaphoreTake(s_model_mux, pdMS_TO_TICKS(200)) != pdTRUE) {
        return true;
    }
    const ats_model_area_t *a = &m->areas[i];
    out->number = a->number;
    strlcpy(out->name, a->name, sizeof(out->name));
    out->armed = a->armed;
    out->alarm = a->alarm;
    out->exit_time = a->exit_time;
    out->entry_time = a->entry_time;
    out->source = map_model_source(a->source);
    out->age_s = (a->source == ATS_MODEL_SOURCE_NONE) ? -1 : (now_ms() - a->last_seen_ms) / 1000;
    xSemaphoreGive(s_model_mux);
    return true;
}

/* One mutex acquisition for the whole snapshot (not per field) --
 * the s_session/model-derived half is copied under the lock, everything
 * else (net/mqtt/heap/config mirrors) is read after releasing it, since
 * none of that touches s_session. On a timeout, returns false with a
 * clearly-degraded snapshot (web_api.c's get_state_snapshot() falls back
 * to the same shape itself, this is defence in depth). */
static bool web_state_snapshot(void *ctx, ats_web_state_snapshot_t *out)
{
    (void)ctx;
    memset(out, 0, sizeof(*out));
    out->state_name = "?";
    out->state_text = "unknown";
    out->last_rx_s = -1;
    out->skew_synced_s = -1;
    out->last_event_user = -1;
    if (xSemaphoreTake(s_model_mux, pdMS_TO_TICKS(200)) != pdTRUE) {
        return false;
    }

    ats_panel_state_t st = ats_panel_session_get_state(&s_session);
    out->state_name = state_name(st);
    out->state_text = ats_mqtt_publisher_panel_state_str(st);
    out->ready = (st == ATS_PANEL_READY);
    int64_t n = now_ms();
    out->in_state_s = (n - ats_panel_session_get_state_entered_ms(&s_session)) / 1000;
    out->reconnects = ats_panel_session_get_reconnect_count(&s_session);
    out->last_rx_s = (s_session.last_rx_ms > 0) ? (n - s_session.last_rx_ms) / 1000 : -1;
    out->backoff_s = (st == ATS_PANEL_BACKOFF) ? (s_session.backoff_until_ms - n) / 1000 : 0;
    if (out->backoff_s < 0) {
        out->backoff_s = 0;
    }
    out->addr = s_cfg.panel_addr;
    out->addr_known = s_cfg.panel_addr_known;
    out->addr_auto = s_cfg.panel_addr_auto;
    strlcpy(out->fw, s_session.version_str, sizeof(out->fw));
    const ats_panel_model_t *m = ats_panel_session_get_model(&s_session);
    out->zone_count = m->zone_count;
    out->area_count = m->area_count;
    out->user_count = m->user_count;

    out->last_event_known = s_last_event.known;
    strlcpy(out->last_event_name, s_last_event.name, sizeof(out->last_event_name));
    out->last_event_area = s_last_event.area;
    out->last_event_zone = s_last_event.zone;
    out->last_event_user = s_last_event.user;
    strlcpy(out->last_event_ts, s_last_event.ts, sizeof(out->last_event_ts));

    xSemaphoreGive(s_model_mux);

    /* Everything below never touches s_session/model -- safe outside the lock. */
    ats_net_get_ssid(out->ssid, sizeof(out->ssid));
    ats_net_get_ip_str(out->ip, sizeof(out->ip));
    out->rssi = ats_net_get_rssi();
    out->iface = ats_net_get_active_iface();
    ats_net_get_wifi_info(&out->wifi_if);
    ats_net_get_eth_info(&out->eth_if);
    strlcpy(out->hostname, s_cfg.hostname, sizeof(out->hostname));
    out->mqtt_connected = ats_mqtt_is_connected();
    /* The effective URI, not the raw host -- the status page and /api/state
     * should show what the device will actually dial, scheme and port
     * included, which is the whole point of having split the field. */
    if (!ats_mqtt_uri_build(s_cfg.mqtt_host, s_cfg.mqtt_port, s_cfg.mqtt_tls,
                            out->mqtt_host, sizeof(out->mqtt_host))) {
        out->mqtt_host[0] = '\0';
    }
    strlcpy(out->mqtt_base, s_cfg.mqtt_base, sizeof(out->mqtt_base));
    out->uptime_s = n / 1000;
    strlcpy(out->fw_version, ats_ota_running_version(), sizeof(out->fw_version));
    out->heap = esp_get_free_heap_size();
    out->heap_min = esp_get_minimum_free_heap_size();
    out->skew_known = s_skew_known;
    out->skew_s = s_skew_seconds;
    out->skew_synced_s = s_skew_known ? (n - s_skew_synced_ms) / 1000 : -1;
    out->control_enabled = s_cfg.control_enabled;
    out->control_pin_set = false;
    for (unsigned i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
        if (s_cfg.control_users[i].pin_hash[0] != '\0') {
            out->control_pin_set = true;
            break;
        }
    }
    out->control_output_enabled = s_cfg.control_output_enabled;
    out->passthrough_enabled = s_cfg.passthrough_enabled;
    return true;
}

static void web_state_request_poll(void *ctx)
{
    (void)ctx;
    s_poll_request = true; /* consumed by panel_task */
}

static void web_state_request_clear_latch(void *ctx)
{
    (void)ctx;
    s_clear_latch_request = true; /* consumed by panel_task, build plan D9 */
}

/* Status page's "Simulate alarm" button. Zero-timeout send -- the HTTP task
 * must never block here, same rule request_poll follows; a full queue
 * (several unconsumed clicks already pending) is reported back to the
 * caller rather than silently dropped, unlike request_poll's coalescing
 * flag, since two different areas must not collapse into one event. */
static bool web_state_request_test_alarm(void *ctx, uint8_t area_number)
{
    (void)ctx;
    return xQueueSend(s_test_alarm_queue, &area_number, 0) == pdTRUE;
}

/* Titan passthrough mode's own status provider -- the panel
 * session and MQTT never start in that boot branch, so every field but
 * fw_version/device_id is a fixed, honest "off" rather than the real
 * web_status_*() above, which would either dangle (no session to read) or
 * lie (report whatever state was last true before the reboot into this
 * mode). Registered unconditionally so web_api.c's other routes (e.g.
 * /notify/test, which also reads the status provider) have something safe
 * to call -- see web_api.c's own passthrough-mode notes. */
static const char *passthrough_status_panel_state(void *ctx)
{
    (void)ctx;
    return "PASSTHROUGH";
}
static bool passthrough_status_false(void *ctx)
{
    (void)ctx;
    return false;
}
static unsigned passthrough_status_zero(void *ctx)
{
    (void)ctx;
    return 0;
}
static const char *passthrough_status_fw_version(void *ctx)
{
    (void)ctx;
    return ats_ota_running_version();
}

/* Same job as on_net_up()'s compute_device_id() call, for the passthrough
 * boot branch -- device_id is still shown on the dashboard/notify-test page,
 * but nothing here should touch MQTT. */
static void passthrough_on_net_up(void *ctx)
{
    (void)ctx;
    compute_device_id();
}

static void on_portal_change(bool ap_active, void *ctx)
{
    (void)ctx;
    if (ap_active) {
        ats_web_portal_start();
    } else {
        ats_web_portal_stop();
    }
}

/* hold the BOOT button 10s to erase config and return to the
 * portal. Polled rather than interrupt-driven -- a 200ms sample period
 * comfortably resolves a 10s hold and needs no ISR-safety reasoning. */
static void boot_button_task(void *arg)
{
    (void)arg;
    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << ATS_BOOT_BUTTON_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io_conf);

    int64_t held_since_ms = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(200));
        if (gpio_get_level(ATS_BOOT_BUTTON_PIN) == 0) { /* active-low */
            if (held_since_ms == 0) {
                held_since_ms = now_ms();
            } else if (now_ms() - held_since_ms >= 10000) {
                ESP_LOGW(TAG, "boot button held 10s -- factory reset");
                ats_config_factory_reset(); /* does not return */
            }
        } else {
            held_since_ms = 0;
        }
    }
}

/* the `panel` task, priority 10, no blocking network
 * call. It waits on the UART RX frame queue with a timeout and falls back
 * to ats_panel_session_tick() for retries/keepalive/backoff timing. */
static void panel_task(void *arg)
{
    (void)arg;
    QueueHandle_t rx_queue = ats_uart_get_rx_queue();
    ats_uart_rx_item_t item;

    for (;;) {
        bool got_frame = (xQueueReceive(rx_queue, &item, pdMS_TO_TICKS(200)) == pdTRUE);

        /* taken once per loop pass around the on_frame()/tick()
         * call, never per model write -- the tick is non-blocking by
         * construction, so this hold is microseconds. portMAX_DELAY is
         * correct here (unlike the web side's 200ms timeout): the only
         * other holder is the web state provider's own row copy, itself
         * bounded to microseconds, so there is nothing for this to wait on
         * for longer than that. */
        xSemaphoreTake(s_model_mux, portMAX_DELAY);
        if (got_frame) {
            ats_panel_session_on_frame(&s_session, &item.frame, now_ms());
        } else {
            ats_panel_session_tick(&s_session, now_ms());
        }
        xSemaphoreGive(s_model_mux);

        /* consumes the HTTP task's coalescing flag. Does not need
         * the model mutex itself -- it only touches s_session.poll's
         * due-times, which nothing outside panel_task ever reads or
         * writes. */
        if (s_poll_request) {
            s_poll_request = false;
            ats_panel_session_poll_now(&s_session);
        }

        /* "Run diagnosis" / "Sync panel clock" MQTT buttons -- same
         * non-blocking drain, same pacing rationale as s_poll_request
         * above. */
        if (s_diag_request) {
            s_diag_request = false;
            ats_panel_session_diag_now(&s_session);
        }
        if (s_clock_sync_request) {
            s_clock_sync_request = false;
            ats_panel_session_clock_sync_now(&s_session);
        }

        /* Status page's "Clear latched alarms" button (build plan D9) --
         * unlike s_poll_request above, this WRITES the model (every zone's.
 * alarm), so it needs its own mutex take around
         * ats_panel_session_clear_latch(). The ESP_LOGW is deliberate: an
         * operator action that changes what a security product displays
         * should be visible in the log afterwards. */
        if (s_clear_latch_request) {
            s_clear_latch_request = false;
            xSemaphoreTake(s_model_mux, portMAX_DELAY);
            ats_panel_session_clear_latch(&s_session);
            xSemaphoreGive(s_model_mux);
            ESP_LOGW(TAG, "operator cleared all latched zone alarms from the status page");
            ats_mqtt_publisher_mark_flag(ATS_MQTT_PUB_FLAG_FULL_STATE);
        }

        /* Status page's "Simulate alarm" test button -- non-blocking drain,
         * same pacing rationale as s_poll_request just above. Unconditional
         * (not gated on CONFIG_ATS_ENABLE_CONTROL): this never sends
         * anything to panel_control's queue, it only publishes. */
        uint8_t test_alarm_area;
        while (xQueueReceive(s_test_alarm_queue, &test_alarm_area, 0) == pdTRUE) {
            ESP_LOGW(TAG, "test alarm: simulating an alarm event for area %u (status page button)",
                     (unsigned)test_alarm_area);
            publish_test_alarm_event(test_alarm_area);
        }

#if CONFIG_ATS_ENABLE_CONTROL
        /* Drain every control command the MQTT task has queued since the
         * last iteration -- non-blocking, since this loop's own timing
         * (the 200ms xQueueReceive above) is what already paces it, not
         * this drain. Only reachable at all when control_enabled made
         * on_mqtt_connected() actually subscribe (on_mqtt_message() is the
         * only producer), so an always-disabled build's queue simply never
         * receives anything -- this loop still costs one empty
         * xQueueReceive(..., 0) per iteration either way, negligible next
         * to the 200ms it's nested inside. */
        ats_mqtt_control_msg_t msg;
        while (xQueueReceive(s_control_msg_queue, &msg, 0) == pdTRUE) {
            /* Control PIN gate: "nothing reaches
             * panel_control's FIFO unauthorised" -- runs BEFORE the
             * ats_panel_session_control_*() calls below, not after. A
             * reject publishes control/result and, for bad_pin/locked_out/
             * not_permitted, a device-origin event immediately, and never
             * touches panel_control's queue at all -- see
             * control_action_name()'s own doc comment for why
             * on_control_result() never sees these three outcomes. */
            ats_control_action_t action = mqtt_control_to_action(&msg);
            char target_id[24];
            control_target_id(action, msg.number, target_id, sizeof(target_id));

            /* Output SET/RESET -- deliberately NEVER
             * reaches ats_control_auth_verify() below (app_config.h's
             * control_output_enabled comment: independent of the PIN/
             * control-user gate). on_mqtt_connected() only subscribes
             * output/+/set when control_output_enabled is on, so reaching
             * this branch at all already implies the checkbox is set. */
            if (msg.kind == ATS_MQTT_CONTROL_OUTPUT_SET) {
                /* Against the operator-entered output_list (2026-09-02), not
                 * a fixed range -- msg.number must be one of the SPECIFIC
                 * numbers configured, not merely a small-enough integer, so
                 * a sparse/non-contiguous list (e.g. {2,3,17,32}) is honoured
                 * rather than silently widened to a contiguous range. */
                if (msg.number > 0xFF ||
                    !ats_model_find_output((ats_panel_model_t *)ats_panel_session_get_model(&s_session),
                                            (uint8_t)msg.number)) {
                    ESP_LOGW(TAG, "control: output %s is not in the configured output list", target_id);
                    continue;
                }
                bool queued = msg.value
                                  ? ats_panel_session_control_output_set(&s_session, (uint8_t)msg.number, -1)
                                  : ats_panel_session_control_output_reset(&s_session, (uint8_t)msg.number, -1);
                if (!queued) {
                    ESP_LOGW(TAG, "control: dropped output command for %u (not READY or panel_control's own queue is full)",
                             (unsigned)msg.number);
                }
                continue;
            }

            ats_control_auth_action_t auth_action;
            if (msg.kind == ATS_MQTT_CONTROL_AREA_SET) {
                auth_action = msg.value ? ATS_CONTROL_AUTH_ARM : ATS_CONTROL_AUTH_DISARM;
            } else {
                auth_action = ATS_CONTROL_AUTH_BYPASS;
            }
            /* area is 1-based and only meaningful for AREA_SET -- verify()
             * itself never consults it for BYPASS (control_auth.h's own
             * contract), so 0 here is fine either way. */
            uint8_t area = (msg.kind == ATS_MQTT_CONTROL_AREA_SET) ? (uint8_t)msg.number : 0;
            int8_t matched_idx = -1;
            ats_control_auth_result_t auth = ats_control_auth_verify(
                s_cfg.control_users, s_cfg.control_pin_arm, auth_action, area,
                msg.code, strlen(msg.code), now_ms(), &matched_idx);
            const char *matched_name = control_user_name(matched_idx);
            if (auth == ATS_CONTROL_AUTH_BAD_PIN) {
                ESP_LOGW(TAG, "control: %s %s rejected -- wrong or missing PIN", control_action_name(action),
                         target_id);
                publish_control_result(control_action_name(action), target_id, "bad_pin", NULL);
                publish_control_pin_event(0xF000 /* control_pin_rejected */, NULL);
                continue;
            }
            if (auth == ATS_CONTROL_AUTH_LOCKED_OUT) {
                ESP_LOGW(TAG, "control: %s %s refused -- locked out after too many wrong PINs",
                         control_action_name(action), target_id);
                publish_control_result(control_action_name(action), target_id, "locked_out", NULL);
                publish_control_pin_event(0xF001 /* control_locked_out */, NULL);
                continue;
            }
            if (auth == ATS_CONTROL_AUTH_NOT_PERMITTED) {
                ESP_LOGW(TAG, "control: %s %s refused -- %s is not authorized for this area",
                         control_action_name(action), target_id, matched_name ? matched_name : "?");
                publish_control_result(control_action_name(action), target_id, "not_permitted", matched_name);
                publish_control_pin_event(0xF002 /* control_area_not_permitted */, matched_name);
                continue;
            }

            bool queued;
            if (msg.kind == ATS_MQTT_CONTROL_AREA_SET) {
                queued = msg.value ? ats_panel_session_control_arm(&s_session, (uint8_t)msg.number, matched_idx)
                                    : ats_panel_session_control_disarm(&s_session, (uint8_t)msg.number, matched_idx);
            } else {
                queued = msg.value ? ats_panel_session_control_bypass(&s_session, msg.number, matched_idx)
                                    : ats_panel_session_control_unbypass(&s_session, msg.number, matched_idx);
            }
            if (!queued) {
                ESP_LOGW(TAG, "control: dropped a command for %u (not READY or panel_control's own queue is full)",
                         (unsigned)msg.number);
            }
        }
#endif
    }
}

void app_main(void)
{
    /* Live log viewer -- installed
     * before anything else logs, so the ring captures the whole boot
     * sequence, not just what happens after this point. See log_capture.h's
     * own header comment (and the design notes) for why the hook itself must never
     * allocate, block, or touch the network. */
    ats_log_capture_install();

    /* Frame hex logging lives at DEBUG so normal
     * operation isn't spammed with it, but it's the single most useful
     * thing on the wire during bring-up -- so raise this one tag.
     *
     * Behind its own flag since 2026-08-20, NOT just CONFIG_ATS_DEV_DIAGNOSTICS:
     * the hex lines are compiled in by that flag, but they only actually
     * appear once this call raises the tag, and when they do they evict
     * everything else from the 96-slot web log ring (log_buffer.h)
 * within seconds at 4800 baud. Any bench experiment whose
     * evidence is an INFO line -- the alarm-latch plan's Stage 2 zone-poll
     * status byte is the live example -- needs the diagnostics lines
     * WITHOUT the flood, which is exactly the pair of states this split
     * makes reachable. Kconfig.projbuild's own help text has the rule. */
#if CONFIG_ATS_DEV_FRAME_HEX
    esp_log_level_set("ats_uart", ESP_LOG_DEBUG);
#endif

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* Generic infra both net_manager (WiFi) and the MQTT component need --
     * owned once here rather than by either, so neither races the other to
     * create it first (net_manager.h's own precondition comment). */
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    ats_config_load(&s_cfg);
    ats_config_load_control_users(s_cfg.control_users);

    /* Before EITHER boot branch starts the web server: the design's page title and
     * heading carry this device's name, and the passthrough branch used to
     * register its handlers before the name existed, so those pages came up
     * titled with the generic fallback. Needs only the base MAC and the loaded
     * config, both available here. */
    resolve_identity();

    /* After resolve_identity(), not before: dev_name is empty until it runs
     * (empty is how "not chosen" is represented), so logging it earlier
     * printed "ATS Connect () booting". */
    ESP_LOGI(TAG, "ATS Connect (%s) booting, board=%s, firmware %s",
             s_cfg.dev_name, ATS_BOARD_NAME, ats_ota_running_version());

    /* created here, well before ats_web_server_start() below (in
     * either boot branch) -- the web state provider's callbacks take this
     * unconditionally, so it must exist before the very first HTTP request
     * could possibly reach one, not merely before panel_task starts. Costs
     * nothing in the passthrough branch, which never registers the state
     * provider and so never actually takes it. */
    s_model_mux = xSemaphoreCreateMutex();
    if (!s_model_mux) {
        /* an allocation failure this early has no
         * recovery path worth building -- log the exact resource and
         * restart rather than run with a NULL mutex every taker above
         * assumes exists. This point is well before ats_ota_confirm_boot_ok()
         * in both boot branches, so a build that structurally can't get this
         * far rolls back automatically instead of boot-looping (the design's
         *  row). */
        ESP_LOGE(TAG, "out of memory creating s_model_mux -- restarting");
        esp_restart();
    }

    /* Same reasoning as s_model_mux immediately above, and for the same
     * reason: the state provider's request_test_alarm callback takes this
     * unconditionally the moment it's registered, well before panel_task
     * exists to drain it. that change: check and restart rather
     * than let a later xQueueSend() against a NULL handle abort instead. */
    s_test_alarm_queue = xQueueCreate(ATS_TEST_ALARM_QUEUE_LEN, sizeof(uint8_t));
    if (!s_test_alarm_queue) {
        ESP_LOGE(TAG, "out of memory creating s_test_alarm_queue -- restarting");
        esp_restart();
    }

    /* "mark the new slot valid only after a successful
     * boot ... roll back automatically otherwise." Gating it on WiFi/panel/
     * MQTT connecting would be wrong, since those are expected to
     * legitimately fail or take time on plenty of healthy boots (no WiFi
     * configured yet, panel not connected) and rollback isn't meant to fire
     * for that -- but the design notes found that isn't the actual bar
     * either: calling this early, right after NVS/event-loop/netif/config
     * init as this line used to, marks the slot valid *before*
     * `ESP_ERROR_CHECK(ats_web_server_start(...))` and the other aborting
     * calls that follow between here and the panel task starting. With
     * `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` (sdkconfig.defaults), an
     * image that faults in any of those boot-loops forever with rollback
     * already cancelled -- rollback only ever gets ONE chance, at the next
     * boot after a crash with the slot still `PENDING_VERIFY` (test 15's own
     * confirmed mechanism). So the real bar is "every
     * call that can abort has already run and succeeded", not merely "basic
     * init succeeded" -- moved to just after `xTaskCreate(panel_task, ...)`
     * below (and to the equivalent point in the passthrough branch, which
     * returns before ever reaching that line) for exactly that reason. */

    if (s_cfg.passthrough_enabled) {
        /* every normal function is off -- no panel
         * session, no MQTT, no HA, no notifications. WiFi and the
         * web server still come up, since the dashboard is the only way to
         * untick the box. This branch never returns to the code below --
         * app_main() ends here, and everything else for this mode runs from
         * the tasks started in it. */
        ESP_LOGW(TAG, "TITAN PASSTHROUGH MODE at boot -- panel session, MQTT, HA, "
                      "and notifications are all OFF. Untick the box on the dashboard to "
                      "resume normal operation.");

        static const ats_web_status_provider_t passthrough_provider = {
            .panel_state_name = passthrough_status_panel_state,
            .panel_ready = passthrough_status_false,
            .zone_count = passthrough_status_zero,
            .area_count = passthrough_status_zero,
            .fw_version = passthrough_status_fw_version,
            .mqtt_connected = passthrough_status_false,
            .device_id = web_status_device_id,
            .ctx = NULL,
        };
        ats_web_api_set_status_provider(&passthrough_provider);

        ESP_ERROR_CHECK(ats_web_server_start(&s_cfg));
        ats_web_portal_register(ats_web_server_handle());
        ats_web_api_register(ats_web_server_handle());

        check_task_created("boot_btn", xTaskCreate(boot_button_task, "boot_btn", 2048, NULL, 2, NULL)); /* still the escape hatch if the dashboard becomes unreachable */
        check_task_created("passthrough", xTaskCreate(ats_passthrough_task, "passthrough", 4096, NULL, 10, NULL));

        /* the design notes, this branch's own equivalent of that change
         * confirm call below: every aborting call this boot path makes
         * (`ats_web_server_start()` above) has already run and succeeded,
         * and this branch never reaches the normal path's own confirm call
         * (it `return`s below) -- without this, a device that boots straight
         * into passthrough would never confirm the image at all. */
        ats_ota_confirm_boot_ok();

        ats_net_set_portal_callback(on_portal_change, NULL);
        ats_net_set_callbacks(passthrough_on_net_up, NULL, NULL);
        apply_wifi_recheck();
        ats_net_set_identity(s_cfg.hostname, s_cfg.dev_name);
        ats_net_eth_cfg_t eth_cfg = build_eth_cfg();
        ats_net_start(s_cfg.wifi_enabled, s_cfg.wifi_ssid, s_cfg.wifi_pass, &eth_cfg);
        return;
    }

    {
        /* Not a stack local: ~7.2 KB (8 * sizeof(ats_notify_rule_t)) does
         * not fit the "main" task's small default stack (4 KB, confirmed by
         * a real stack-protection-fault panic at this exact line
         * 2026-08-14). Shares web_api.c's editor buffer rather than keeping
         * its own: this runs once, at boot, before the web server's
         * task exists, so the two can never overlap. */
        ats_notify_rule_t *rules = ats_notify_rules_scratch();
        uint8_t rule_count;
        ats_config_load_notify_rules(rules, &rule_count);
        ats_notify_rules_set_all(rules, rule_count);
        ESP_LOGI(TAG, "loaded %u notification rule(s)", (unsigned)rule_count);
    }
    ats_notify_http_set_failure_cb(on_notify_failure, NULL);
    ats_notify_http_init();

    /* the web server (setup wizard + dashboard) is
     * always up, whether or not WiFi is provisioned yet -- it's how a
     * cold-boot device gets provisioned in the first place.
     * Started before the panel address is even known: the status provider
     * below reads s_session lazily on every request, so it's harmless for
     * it to report "idle" for however long the auto-detect scan below
     * takes -- and moving it up here means a fresh device's captive portal
     * comes up immediately instead of waiting out the scan first. */
    ESP_ERROR_CHECK(ats_web_server_start(&s_cfg));
    ats_web_portal_register(ats_web_server_handle());
    static const ats_web_status_provider_t status_provider = {
        .panel_state_name = web_status_panel_state,
        .panel_ready = web_status_panel_ready,
        .zone_count = web_status_zone_count,
        .area_count = web_status_area_count,
        .fw_version = web_status_fw_version,
        .mqtt_connected = web_status_mqtt_connected,
        .device_id = web_status_device_id,
        .ctx = NULL,
    };
    ats_web_api_set_status_provider(&status_provider);
    static const ats_web_state_provider_t state_provider = {
        .zone_at = web_state_zone_at,
        .area_at = web_state_area_at,
        .snapshot = web_state_snapshot,
        .request_poll = web_state_request_poll,
        .request_test_alarm = web_state_request_test_alarm,
        .request_clear_latch = web_state_request_clear_latch,
        .ctx = NULL,
    };
    ats_web_api_set_state_provider(&state_provider);
    ats_web_api_register(ats_web_server_handle());

    check_task_created("boot_btn", xTaskCreate(boot_button_task, "boot_btn", 2048, NULL, 2, NULL));

    /* UART has to be up (TX/RX usable) before either the address scan or
     * the real session can run, but the scan itself doesn't know the
     * address yet -- start with a placeholder resp_type and correct it once
     * an address is settled (ats_uart_set_resp_type() below). Safe because
     * the scan only ever looks for a short ACK (TYPE 0x41), whose shape
     * doesn't depend on resp_type at all -- see panel_addr_scan.h. */
    ats_uart_start(ats_frame_type_resp(0));

    if (!s_cfg.panel_addr_known) {
        /* Address auto-detect. This
         * blocks app_main for up to ~8s worst case (four addresses, 2s
         * login timeout each) -- acceptable because it only runs once, at
         * commissioning (or after the portal's address field is cleared to
         * force a rescan), and the web server/WiFi above are already up by
         * this point so it doesn't delay the captive portal. */
        ESP_LOGI(TAG, "panel address not set -- running auto-detect scan");
        ats_addr_scan_t scan;
        ats_panel_transport_t scan_transport = { .ctx = NULL, .write = ats_uart_write };
        ats_addr_scan_init(&scan, &scan_transport, s_cfg.panel_pass);
        ats_addr_scan_start(&scan, now_ms());

        QueueHandle_t rx_queue = ats_uart_get_rx_queue();
        ats_uart_rx_item_t item;
        while (!ats_addr_scan_is_done(&scan)) {
            if (xQueueReceive(rx_queue, &item, pdMS_TO_TICKS(50)) == pdTRUE) {
                ats_addr_scan_on_frame(&scan, &item.frame, now_ms());
            } else {
                ats_addr_scan_tick(&scan, now_ms());
            }
        }

        uint8_t detected;
        if (ats_addr_scan_result(&scan, &detected)) {
            ESP_LOGI(TAG, "panel address auto-detected: %u", (unsigned)detected);
            s_cfg.panel_addr = detected;
            s_cfg.panel_addr_known = true;
            s_cfg.panel_addr_auto = true; /* distinguishes this from a manually-set address on the status page */
            if (!ats_config_save(&s_cfg)) {
                ESP_LOGE(TAG, "failed to save auto-detected panel address -- will rescan next boot");
            }
        } else {
            /* wrong password, wrong address and a dead cable are
             * indistinguishable -- the scan can only report that nothing
             * answered, never which. Fall back to address 1 (both of
             * a real panels) so a device with a real link still comes up;
             * panel_addr_known stays false so this reruns next boot, and
             * the portal's manual override is the escape hatch for anyone
             * actually stuck. */
            ESP_LOGW(TAG, "panel address auto-detect: no address 0-3 responded -- assuming address 1; "
                          "check wiring/password or set the address manually in the portal");
            s_cfg.panel_addr = 1;
        }
    }
    ats_uart_set_resp_type(ats_frame_type_resp(s_cfg.panel_addr));

    ats_panel_config_t panel_cfg = {
        .addr = s_cfg.panel_addr,
    };
    strncpy(panel_cfg.password, s_cfg.panel_pass, sizeof(panel_cfg.password) - 1);

    ats_panel_transport_t transport = {
        .ctx = NULL,
        .write = ats_uart_write,
    };

    if (!ats_panel_session_init(&s_session, &panel_cfg, &transport, on_state_change, NULL)) {
        ESP_LOGE(TAG, "invalid panel config (addr=%u, password len=%u) -- not starting",
                 panel_cfg.addr, (unsigned)strlen(panel_cfg.password));
        return;
    }
    ats_panel_session_set_event_cb(&s_session, on_event, NULL);
    /* periodic polling is off by default (both fields
     * 0), so this just carries whatever the config says -- the startup
     * seed happens regardless, every time READY is entered. */
    ats_panel_session_set_poll_config(&s_session, s_cfg.poll_zone_s, s_cfg.poll_area_s, s_cfg.poll_output_s);
    ats_panel_session_set_poll_cb(&s_session, on_poll_result, NULL);
    /* which areas are in use. Both masks 0 by default, meaning "derive
     * from zone membership", so an untouched install needs no configuration
     * and a reprogrammed panel is followed automatically. */
    ats_panel_session_set_area_enable(&s_session, s_cfg.area_force_on, s_cfg.area_force_off);
    ats_panel_session_set_output_list(&s_session, s_cfg.output_list, s_cfg.output_count);
    /* the only panel write enabled by default -- cfg
     * carries whatever the dashboard says (default true, app_config.c).
     * ats_sntp_get_local_now() itself returns false until SNTP has synced
     * at least once, so this is safe to wire up even before WiFi is up. */
    ats_panel_session_set_clock_config(&s_session, s_cfg.clock_sync,
                                        ats_sntp_get_local_now, NULL,
                                        on_clock_result, NULL);
    /* "Panel status" plan, 2026-08-28: read-only diagnostics (supply/EOL/
     * DGP/RAS presence) -- runs once per READY entry (boot + every
     * reconnect) unconditionally, plus on demand via the "Run diagnosis"
     * MQTT button. No enable flag, unlike clock sync: this never writes to
     * the panel. */
    ats_panel_session_set_diag_cb(&s_session, on_diag_result, NULL);
#if CONFIG_ATS_ENABLE_CONTROL
    ats_panel_session_set_control_cb(&s_session, on_control_result, NULL);
    /* Created regardless of control_enabled (the runtime gate) -- cheap,
     * and on_mqtt_message() is simply never installed as esp-mqtt's
     * message callback / never has anything to subscribe to when the
     * runtime gate is off, so nothing ever posts to this queue in that
     * case either way. */
    s_control_msg_queue = xQueueCreate(ATS_CONTROL_MSG_QUEUE_LEN, sizeof(ats_mqtt_control_msg_t));
    if (!s_control_msg_queue) {
        ESP_LOGE(TAG, "out of memory creating s_control_msg_queue -- restarting");
        esp_restart();
    }
#endif

    /* Started before the panel task exists so there's no window where two
     * tasks could touch s_session at once -- app_main doesn't touch it
     * again after this. */
    ats_panel_session_start(&s_session, now_ms());

    check_task_created("panel", xTaskCreate(panel_task, "panel", 6144, NULL, 10, NULL)); /* */

    /* every aborting call this boot path makes
     * (`ats_web_server_start()`, well above) has now run and succeeded --
     * see this function's own top comment for why "basic init succeeded" was
     * the wrong bar and this is the right one. `ats_mqtt_publisher_start()`/
     * `ats_net_start()` below create tasks and start drivers but never
     * `ESP_ERROR_CHECK()`/abort, so nothing after this line can still cancel
     * a rollback that should have fired. */
    ats_ota_confirm_boot_ok();

    /* the publisher task. Safe to start now that
     * s_session/s_cfg/s_device_id/s_model_mux all exist -- it does nothing
     * until something marks an intent or enqueues a message, which nothing
     * has done yet at this point in boot. */
    ats_mqtt_publisher_deps_t pub_deps = {
        .model_mutex = s_model_mux,
        .session = &s_session,
        .cfg = &s_cfg,
        .device_id = s_device_id,
    };
    ats_mqtt_publisher_start(&pub_deps);

    /* ats_net_start() moved here, to the very end
     * of app_main(), deliberately AFTER s_control_msg_queue,
     * ats_panel_session_init()/start() and xTaskCreate(panel_task) all
     * exist. At its old position (right after the web server, before the
     * UART/address-scan/panel-session setup above) WiFi association plus a
     * local broker connect routinely finished before that setup did --
     * fast enough that an inbound MQTT control message could call
     * xQueueSend() on a still-NULL s_control_msg_queue (configASSERT ->
     * abort -> reboot), and on_mqtt_connected() could mark full_state from
     * a zero-initialised s_session. Nothing before this line needs the
     * network: the web server serves whatever the status/state providers
     * report (the design notes handles a not-yet-started session/task gracefully),
     * and the address auto-detect scan above talks to the panel over the
     * UART only. */
    ats_net_set_portal_callback(on_portal_change, NULL);
    ats_net_set_callbacks(on_net_up, NULL, NULL);
    /* Before ats_net_start(), not after: the DHCP hostname has to be set on
     * each netif before that interface comes up (net_manager.c's
     * apply_mdns_identity()/apply_wifi_netif_hostnames(), ats_eth_start()). */
    apply_wifi_recheck();
    ats_net_set_identity(s_cfg.hostname, s_cfg.dev_name);
    ats_net_eth_cfg_t eth_cfg = build_eth_cfg();
    ats_net_start(s_cfg.wifi_enabled, s_cfg.wifi_ssid, s_cfg.wifi_pass, &eth_cfg);
}
