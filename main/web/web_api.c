#include "web_api.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "app_config.h"
#include "ats_ota.h"
#include "ats_ota_image.h"
#include "ats_uart.h"   /* ats_uart_get_link_stats() -- panel-link health in /api/status */
#include "board_config.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "json_build.h"
#include "log_buffer.h"
#include "mqtt_topics.h"
#include "net_manager.h"
#include "notify_http.h"
#include "notify_rules.h"
#include "notify_template.h"
#include "passthrough.h"
#include "web_server.h"
#include "web_settings.h"
#include "web_state_classify.h"

static const char *TAG = "web_api";

static ats_web_status_provider_t s_status;
static ats_web_state_provider_t  s_state;

void ats_web_api_set_status_provider(const ats_web_status_provider_t *provider)
{
    s_status = *provider;
}

void ats_web_api_set_state_provider(const ats_web_state_provider_t *provider)
{
    s_state = *provider;
}

/* the design's reboot-pending banner -- set whenever a settings section that
 * needs one (ats_settings_section_needs_reboot()) is saved, shown on the
 * home page and every settings page until the next boot. One bool, cleared
 * on boot by construction (it's never persisted). */
static bool s_reboot_pending;

/* ---- tiny x-www-form-urlencoded helpers (no JSON parser exists yet -- the
 * HTML forms below need none; see web_api.h's header comment). ---- */

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *in, char *out, size_t out_cap)
{
    size_t oi = 0;
    for (size_t i = 0; in[i] != '\0' && oi + 1 < out_cap; i++) {
        if (in[i] == '+') {
            out[oi++] = ' ';
        } else if (in[i] == '%' && in[i + 1] && in[i + 2]) {
            int hi = hex_nibble(in[i + 1]);
            int lo = hex_nibble(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out[oi++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
            out[oi++] = in[i];
        } else {
            out[oi++] = in[i];
        }
    }
    out[oi] = '\0';
}

/* Finds `key=value` in a urlencoded body and decodes `value` into `out`
 * (empty string, returning false, if the key isn't present at all). */
static bool form_get(const char *body, const char *key, char *out, size_t out_cap)
{
    size_t key_len = strlen(key);
    const char *p = body;
    while (p != NULL && *p != '\0') {
        const char *eq = strchr(p, '=');
        if (!eq) {
            break;
        }
        const char *amp = strchr(eq, '&');
        size_t field_len = (size_t)(eq - p);
        if (field_len == key_len && strncmp(p, key, key_len) == 0) {
            size_t val_len = amp ? (size_t)(amp - eq - 1) : strlen(eq + 1);
            /* Sized for the largest field that goes through this function:
             * the notify page's 511-char body template, which
             * url-encoding can expand close to 3x (every '"', '{', '}', ':'
             * becomes a 3-byte %XX escape). */
            char raw[1600];
            if (val_len >= sizeof(raw)) {
                val_len = sizeof(raw) - 1;
            }
            memcpy(raw, eq + 1, val_len);
            raw[val_len] = '\0';
            url_decode(raw, out, out_cap);
            return true;
        }
        p = amp ? amp + 1 : NULL;
    }
    out[0] = '\0';
    return false;
}

static void html_escape(const char *in, char *out, size_t out_cap)
{
    size_t oi = 0;
    for (size_t i = 0; in[i] != '\0' && oi + 6 < out_cap; i++) {
        switch (in[i]) {
        case '"': memcpy(out + oi, "&quot;", 6); oi += 6; break;
        case '&': memcpy(out + oi, "&amp;", 5); oi += 5; break;
        case '<': memcpy(out + oi, "&lt;", 4); oi += 4; break;
        case '>': memcpy(out + oi, "&gt;", 4); oi += 4; break;
        default: out[oi++] = in[i];
        }
    }
    out[oi] = '\0';
}

/* the one chunking helper every page (old and new) sends
 * interpolated fragments through -- constant markup goes straight from
 * `.rodata` via send_raw_chunk() with no buffer at all.
 *
 * A browser is free to abandon a request at any time. Before 2026-08-17 we
 * discarded httpd_resp_send_chunk()'s return value, so one client reset made
 * every remaining fragment call send() again, producing a burst of
 * ENOTCONN warnings followed by a keep-alive ECONNRESET. Both macros below
 * return ESP_FAIL from the current response function on the first failed
 * write; esp_http_server then closes that session instead of reading it
 * again. Every function using them therefore returns esp_err_t. */
static esp_err_t send_chunk_impl(httpd_req_t *req, const char *fmt, ...)
{
    char buf[700];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return httpd_resp_send_chunk(req, buf,
        n > 0 && (size_t)n < sizeof(buf) ? n : HTTPD_RESP_USE_STRLEN);
}

static esp_err_t send_area_use_fieldset(httpd_req_t *req, const ats_config_t *cfg);

#define send_chunk(req_, ...) \
    do { \
        if (send_chunk_impl((req_), __VA_ARGS__) != ESP_OK) { \
            return ESP_FAIL; \
        } \
    } while (0)

#define send_raw_chunk(req_, buf_, len_) \
    do { \
        if (httpd_resp_send_chunk((req_), (buf_), (len_)) != ESP_OK) { \
            return ESP_FAIL; \
        } \
    } while (0)

static bool read_body(httpd_req_t *req, char *buf, size_t buf_cap)
{
    if (req->content_len == 0 || req->content_len >= buf_cap) {
        return false;
    }
    int remaining = (int)req->content_len;
    int total = 0;
    while (remaining > 0) {
        int r = httpd_req_recv(req, buf + total, (size_t)remaining);
        if (r <= 0) {
            return false;
        }
        total += r;
        remaining -= r;
    }
    buf[total] = '\0';
    return true;
}

static bool is_all_digits(const char *s, size_t exact_len)
{
    size_t len = strlen(s);
    if (len != exact_len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (!isdigit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

static bool is_provisioned(const ats_config_t *cfg)
{
    return cfg->web_pass_hash[0] != '\0';
}

/* ---- pages ---- */

static const char PAGE_HEAD_FMT[] =
    /* Every response also carries `; charset=utf-8` on its Content-Type
     * header (2026-08-27). Panel-supplied names are real UTF-8 from the word
     * table -- "Gebied \u00e9\u00e9n" is c3 a9 in ats_words_nl.c -- but a
     * bare `application/json` left the browser to guess when /api/state is
     * opened directly, and a Latin-1 guess renders it "Gebied \u00c3\u00a9\u00c3\u00a9n".
     * The HTML pages were already safe via the meta tag below; JSON and the
     * plain-text log had no such fallback. MQTT was never affected -- those
     * payloads are raw bytes and Home Assistant decodes UTF-8. */
    "<!doctype html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>%s</title>"
    "<style>body{font-family:sans-serif;max-width:480px;margin:2em auto;padding:0 1em}"
    "fieldset{margin-bottom:1.5em}label{display:block;margin-top:0.6em}"
    "input,select{width:100%%;box-sizing:border-box;padding:0.4em;margin-top:0.2em}"
    "button{margin-top:1em;padding:0.6em 1.2em}.err{color:#b00020}.ok{color:#0a7a0a}</style>"
    "</head><body><h1>%s</h1>";

/* PAGE_HEAD_FMT with this device's name substituted into both the <title>
 * and the <h1>, built once at server start.
 *
 * Why a runtime buffer rather than a format at each call site: the head is
 * used from fifteen places, some as a raw chunk and some as a `%s` argument
 * inside a larger snprintf. Baking the name in once leaves every one of those
 * uses working unchanged, and costs one buffer instead of fifteen edits.
 *
 * The name matters because an installer with more than one bridge open has
 * nothing else to tell the tabs apart -- the pages are identical and only the
 * URL differs, which is exactly how you end up reconfiguring the wrong panel. */
static char s_page_head[768];

static void build_page_head(const ats_config_t *cfg)
{
    char name_esc[80];
    /* The DISPLAY name, not the network name: it is what the operator actually
     * chose and what Home Assistant shows for the same device, so the two
     * agree. main.c's resolve_identity() has already given it a per-device
     * default by this point, so an unconfigured unit is still distinguishable.
     * Falls back to the network name and then to the product name, because a
     * page titled with a blank is worse than one titled generically. */
    const char *name = ATS_CFG_DEV_NAME_DEFAULT;
    if (cfg != NULL && cfg->dev_name[0] != '\0') {
        name = cfg->dev_name;
    } else if (cfg != NULL && cfg->hostname[0] != '\0') {
        name = cfg->hostname;
    }
    html_escape(name, name_esc, sizeof(name_esc));
    snprintf(s_page_head, sizeof(s_page_head), PAGE_HEAD_FMT, name_esc, name_esc);
}

static const char PAGE_TAIL[] = "</body></html>";

/* one flash string, sent as its own chunk by the pages that want
 * it. Deliberately NOT folded into PAGE_HEAD -- the setup page (no auth
 * yet) and the passthrough banner page must not show navigation to pages
 * that don't apply to their state. */
static const char NAV[] =
    "<p><a href=\"/\">Home</a> &middot; <a href=\"/status\">Status</a> &middot; "
    "<a href=\"/settings?p=panel\">Settings</a> &middot; <a href=\"/notify\">Notifications</a> &middot; "
    "<a href=\"/ota\">Firmware</a> &middot; "
    "<a href=\"/logs\">Live log</a> &middot; <a href=\"/service\">Service</a></p>";

static void send_setup_page(httpd_req_t *req, const char *notice)
{
    char buf[2200];
    int n = snprintf(buf, sizeof(buf),
        "%s"
        "<p>First-time setup. Connect this device to your WiFi network and "
        "your ATS Classic panel.</p>"
        "%s%s%s"
        "<form method=\"POST\" action=\"/setup\">"
        "<fieldset><legend>WiFi</legend>"
        "<label>Network name (SSID)<input name=\"wifi_ssid\" required maxlength=\"63\"></label>"
        "<label>Password<input name=\"wifi_pass\" type=\"password\" maxlength=\"63\"></label>"
        "</fieldset>"
        "<fieldset><legend>Panel</legend>"
        "<label>Security password (10 digits, from the keypad)"
        "<input name=\"panel_pass\" maxlength=\"10\" placeholder=\"0123456789\"></label>"
        "<label>Language<select name=\"lang\">"
        "<option value=\"nl\">Nederlands</option><option value=\"en\">English</option>"
        "</select></label>"
        "</fieldset>"
        "<fieldset><legend>Web UI password</legend>"
        "<label>Password (min. 4 characters)<input name=\"web_pass\" type=\"password\" required></label>"
        "<label>Confirm<input name=\"web_pass_confirm\" type=\"password\" required></label>"
        "</fieldset>"
        "<button type=\"submit\">Save and connect</button>"
        "</form>%s",
        s_page_head,
        notice ? "<p class=\"err\">" : "", notice ? notice : "", notice ? "</p>" : "",
        PAGE_TAIL);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, buf, n > 0 && (size_t)n < sizeof(buf) ? n : HTTPD_RESP_USE_STRLEN);
}

/* The one page in the product that has to hand the installer a way back to a
 * device that is, at that moment, about to disappear off the network they are
 * standing on. Before the per-device network name (2026-08-27) there was
 * nothing honest to point at -- "ats-connect.local" would have been a guess
 * that collides on any site with two bridges -- so this page could only say
 * "check your router". Now the name is known here and specific to this unit,
 * so it can be a link.
 *
 * cfg->hostname is populated by main.c's resolve_hostname(), which runs before
 * the web server exists in both boot branches; setup_post_handler()'s
 * ats_config_save() then persists it, so the name shown here is the one the
 * device answers to afterwards. The empty-hostname branch is defensive only --
 * it cannot happen through app_main() -- and degrades to the old wording
 * rather than to a broken link. */
static void send_provisioning_result_page(httpd_req_t *req)
{
    const ats_config_t *cfg = ats_web_server_config();
    char host_esc[ATS_HOSTNAME_MAX * 2] = "";
    if (cfg != NULL) {
        html_escape(cfg->hostname, host_esc, sizeof(host_esc));
    }

    /* 1800, against a measured worst case of ~1425. Was 1600 against ~1265;
     * the head grew by up to two escaped 79-byte device names on 2026-08-27
     * when the page title and heading started carrying them. Truncation here
     * would send half a page with no closing tags, so the margin is
     * deliberate -- re-measure if this text grows much. */
    char buf[1600];
    int n;
    if (host_esc[0] != '\0') {
        n = snprintf(buf, sizeof(buf),
            "%s<p class=\"ok\">Saved.</p>"
            "<p>The device is restarting to join your WiFi network. This page "
            "(and its WiFi network) will disconnect in a few seconds.</p>"
            "<p>After that it should be reachable at "
            "<b><a href=\"http://%s.local/\">http://%s.local/</a></b> &mdash; "
            "give it about half a minute, and reconnect this phone or laptop to "
            "your own WiFi first, because the link cannot work while you are "
            "still on the setup network.</p>"
            "<p>If that name does not resolve, this network or browser does not "
            "do mDNS; find the device by its IP address in your router instead, "
            "or use the Home Assistant MQTT device page once it connects. If it "
            "can't connect within 5 minutes this portal reopens automatically "
            "so you can try again.</p>%s",
            s_page_head, host_esc, host_esc, PAGE_TAIL);
    } else {
        n = snprintf(buf, sizeof(buf),
            "%s<p class=\"ok\">Saved.</p>"
            "<p>The device is restarting to join your WiFi network. This page (and "
            "its WiFi network) will disconnect in a few seconds. If it succeeds, the "
            "device will be reachable on your network at its new address (check your "
            "router, or use the Home Assistant MQTT device page once it connects). "
            "If it can't connect within 5 minutes this portal reopens automatically "
            "so you can try again.</p>%s",
            s_page_head, PAGE_TAIL);
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, buf, n > 0 && (size_t)n < sizeof(buf) ? n : HTTPD_RESP_USE_STRLEN);
}

/* New STA credentials only take effect on a reboot -- net_manager.h's own
 * header comment explains why there is no live-reconfiguration entry point
 * any more (it crashed twice on real hardware, 2026-08-14). Delayed by a
 * couple of seconds, on its own task, so the HTTP response above has time
 * to actually reach the phone/laptop still on the AP before that AP goes
 * away as part of the restart. */
static void reboot_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();
}

/* Best-effort snapshot fetch shared by every page below -- on a model-mutex
 * timeout (main.c's provider returns false), fills `out` with a safe,
 * clearly-degraded snapshot rather than leaving it uninitialized (the design notes
 * rule 2: "a hung panel task must degrade the page, not the device"). */
static void get_state_snapshot(ats_web_state_snapshot_t *out)
{
    if (s_state.snapshot == NULL || !s_state.snapshot(s_state.ctx, out)) {
        memset(out, 0, sizeof(*out));
        out->state_name = "?";
        out->state_text = "unknown";
        out->last_rx_s = -1;
        out->skew_synced_s = -1;
        out->last_event_area = 0;
        out->last_event_zone = 0;
        out->last_event_user = -1;
    }
}

/* the Connection block, in two forms sharing one snapshot so the
 * home page and /status can never disagree about the same fact -- `full`
 * false is the dashboard's traditional short summary, `full` true is
 * the design notes table A in its entirety. */
static esp_err_t render_connection_block(httpd_req_t *req, const ats_web_state_snapshot_t *s, bool full)
{
    char hostname_esc[80], ssid_esc[70], mqtt_host_esc[160];
    html_escape(s->hostname, hostname_esc, sizeof(hostname_esc));
    html_escape(s->ssid, ssid_esc, sizeof(ssid_esc));
    html_escape(s->mqtt_host, mqtt_host_esc, sizeof(mqtt_host_esc));

    send_chunk(req, "<fieldset><legend>Status</legend>");
    send_chunk(req, "<p>Panel: <b title=\"%s\">%s</b> (%u zone(s), %u area(s))<br>", s->state_name, s->state_text,
               s->zone_count, s->area_count);
    send_chunk(req, "Device ID: <code>%s</code><br>", s_status.device_id(s_status.ctx));
    send_chunk(req, "Firmware: %s<br>", s->fw[0] ? s->fw : "(unknown)");
    send_chunk(req, "MQTT: <b>%s</b><br>", s->mqtt_connected ? "connected" : "not connected");
    send_chunk(req, "Reachable at: <b>http://%s.local/</b></p>", hostname_esc);
    if (!full) {
        send_chunk(req, "</fieldset>");
        return ESP_OK;
    }

    char dur[32];
    ats_web_format_duration(s->in_state_s, dur, sizeof(dur));
    send_chunk(req, "<p>Connected %s, %u reconnect(s) since boot.</p>", dur,
               s->reconnects);
    if (!s->ready && s->backoff_s > 0) {
        send_chunk(req, "<p>Retrying in %llds.</p>", (long long)s->backoff_s);
    }
    if (s->last_rx_s >= 0) {
        send_chunk(req, "<p>Last heard from panel: %llds ago.</p>", (long long)s->last_rx_s);
    }
    send_chunk(req, "<p>Panel address: %u (%s)<br>", s->addr,
               !s->addr_known ? "not yet determined" : (s->addr_auto ? "auto-detected" : "set manually"));
    send_chunk(req, "Users discovered: %u</p>", s->user_count);
    if (s->skew_known) {
        send_chunk(req, "<p>Clock skew: %ds", (int)s->skew_s);
        if (s->skew_synced_s >= 0) {
            send_chunk(req, ", last synced %llds ago", (long long)s->skew_synced_s);
        }
        send_chunk(req, "</p>");
    }
    send_chunk(req, "<p>MQTT broker: %s<br>Base topic: %s</p>", mqtt_host_esc[0] ? mqtt_host_esc : "(not configured)",
               s->mqtt_base);
    /* One line per interface this board HAS, not just the active one: with
     * both linked they really do both run, each with its own DHCP lease, and
     * during bring-up "is WiFi still up, and at what address?" is exactly
     * the question a single active-interface line could not answer. the design's
     * route-priority rule decides which one carries traffic; that one is
     * marked, rather than being the only one shown. SSID/RSSI stay on the
     * WiFi line only -- they mean nothing anywhere else. */
    send_chunk(req, "<p>Network:");
    if (s->eth_if.present) {
        send_chunk(req, "<br>&nbsp;Ethernet: %s", s->eth_if.up ? s->eth_if.ip : "not connected");
        if (s->eth_if.up) {
            send_chunk(req, ", gateway %s", s->eth_if.gw[0] ? s->eth_if.gw : "-");
        }
        if (s->iface == ATS_NET_IFACE_ETHERNET) {
            send_chunk(req, " <b>(active)</b>");
        }
    }
    if (s->wifi_if.present) {
        send_chunk(req, "<br>&nbsp;WiFi: %s", s->wifi_if.up ? s->wifi_if.ip : "not connected");
        if (s->wifi_if.up) {
            send_chunk(req, ", gateway %s, %s, RSSI %d dBm", s->wifi_if.gw[0] ? s->wifi_if.gw : "-",
                       ssid_esc[0] ? ssid_esc : "(unknown SSID)", (int)s->rssi);
        }
        if (s->iface == ATS_NET_IFACE_WIFI) {
            send_chunk(req, " <b>(active)</b>");
        }
    }
    if (!s->eth_if.present && !s->wifi_if.present) {
        send_chunk(req, " no interface started");
    }
    send_chunk(req, "</p>");
    ats_web_format_duration(s->uptime_s, dur, sizeof(dur));
    send_chunk(req, "<p>Device uptime: %s. Firmware %s. Free heap %u bytes (min %u).</p>",
               dur, s->fw_version, (unsigned)s->heap, (unsigned)s->heap_min);
    send_chunk(req, "<p>Control: arm/disarm over MQTT %s%s. Output control over MQTT %s.<br>Service mode: %s.</p>",
               s->control_enabled ? "on" : "off", s->control_enabled && s->control_pin_set ? ", PIN set" : "",
               s->control_output_enabled ? "on" : "off",
               s->passthrough_enabled ? "on" : "off");
    if (s->last_event_known) {
        char name_esc[40];
        html_escape(s->last_event_name, name_esc, sizeof(name_esc));
        send_chunk(req, "<p>Last event: <b>%s</b>", name_esc);
        if (s->last_event_area > 0) {
            send_chunk(req, ", area %d", s->last_event_area);
        }
        if (s->last_event_zone > 0) {
            send_chunk(req, ", zone %d", s->last_event_zone);
        }
        if (s->last_event_user >= 0) {
            send_chunk(req, ", user %d", s->last_event_user);
        }
        send_chunk(req, ", %s</p>", s->last_event_ts);
    }
    send_chunk(req, "</fieldset>");
    return ESP_OK;
}

/* `/` is the home page now -- Connection block, nav, the
 * reboot-pending banner, Reboot in its own form. No settings form at all
 * (that's what let Reboot silently discard unsaved edits). */
static esp_err_t send_home_page(httpd_req_t *req, const char *notice)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    send_raw_chunk(req, s_page_head, strlen(s_page_head));
    send_raw_chunk(req, NAV, sizeof(NAV) - 1);
    if (notice) {
        send_chunk(req, "<p class=\"ok\">%s</p>", notice);
    }
    if (s_reboot_pending) {
        send_chunk(req, "<p class=\"err\">Settings saved. Reboot to apply them.</p>");
    }

    ats_web_state_snapshot_t snap;
    get_state_snapshot(&snap);
    if (render_connection_block(req, &snap, false) != ESP_OK) {
        return ESP_FAIL;
    }

    send_chunk(req,
        "<form method=\"POST\" action=\"/reboot\"><button type=\"submit\">Reboot device</button></form>");

    send_raw_chunk(req, PAGE_TAIL, sizeof(PAGE_TAIL) - 1);
    send_raw_chunk(req, NULL, 0);
    return ESP_OK;
}

/* the design's four settings sections. Each renders its own <form
 * method="POST" action="/settings"> with a hidden `sect` field
 * (the design's fail-closed dispatch) and only the fields that section owns. */
static esp_err_t send_settings_page(httpd_req_t *req, const ats_config_t *cfg, ats_settings_section_t sect,
                                    const char *notice, const char *error)
{
    char dev_name_esc[ATS_CFG_STR_MAX * 2], hostname_esc[ATS_HOSTNAME_MAX * 2];
    char mqtt_host_esc[ATS_CFG_STR_MAX * 2], mqtt_user_esc[ATS_CFG_STR_MAX * 2];
    char mqtt_base_esc[ATS_CFG_STR_MAX * 2], ha_prefix_esc[ATS_CFG_STR_MAX * 2];
    html_escape(cfg->dev_name, dev_name_esc, sizeof(dev_name_esc));
    html_escape(cfg->hostname, hostname_esc, sizeof(hostname_esc));
    html_escape(cfg->mqtt_host, mqtt_host_esc, sizeof(mqtt_host_esc));
    html_escape(cfg->mqtt_user, mqtt_user_esc, sizeof(mqtt_user_esc));
    html_escape(cfg->mqtt_base, mqtt_base_esc, sizeof(mqtt_base_esc));
    html_escape(cfg->ha_prefix, ha_prefix_esc, sizeof(ha_prefix_esc));

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    send_raw_chunk(req, s_page_head, strlen(s_page_head));
    send_raw_chunk(req, NAV, sizeof(NAV) - 1);
    if (error) {
        send_chunk(req, "<p class=\"err\">%s</p>", error);
    } else if (notice) {
        send_chunk(req, "<p class=\"ok\">%s</p>", notice);
        if (s_reboot_pending) {
            /* Named precisely for the device section: the page name now
             * changes at once, so a bare "reboot to apply this" would look
             * like it had not been applied. The two that genuinely wait are
             * the mDNS instance name and the Home Assistant device name,
             * both set once at boot (main.c's ats_net_set_identity(), and
             * discovery published at MQTT connect). */
            send_chunk(req, "<p class=\"err\">%s</p>",
                sect == ATS_SETTINGS_SECT_DEVICE
                    ? "Saved. The &lt;name&gt;.local address and the Home Assistant device name "
                      "follow after a reboot."
                    : "Reboot to apply this.");
        }
    }
    send_chunk(req,
        "<p><a href=\"/settings?p=panel\"%s>Panel</a> &middot; <a href=\"/settings?p=mqtt\"%s>MQTT</a> &middot; "
        "<a href=\"/settings?p=control\"%s>Control</a> &middot; <a href=\"/settings?p=device\"%s>Device</a> "
        "&middot; <a href=\"/settings?p=wifi\"%s>WiFi</a></p>",
        sect == ATS_SETTINGS_SECT_PANEL ? " style=\"font-weight:bold\"" : "",
        sect == ATS_SETTINGS_SECT_MQTT ? " style=\"font-weight:bold\"" : "",
        sect == ATS_SETTINGS_SECT_CONTROL ? " style=\"font-weight:bold\"" : "",
        sect == ATS_SETTINGS_SECT_DEVICE ? " style=\"font-weight:bold\"" : "",
        sect == ATS_SETTINGS_SECT_WIFI ? " style=\"font-weight:bold\"" : "");
#ifdef ATS_BOARD_HAS_ETHERNET
    send_chunk(req, "<p><a href=\"/settings?p=ethernet\"%s>Ethernet</a></p>",
               sect == ATS_SETTINGS_SECT_ETHERNET ? " style=\"font-weight:bold\"" : "");
#endif
    send_chunk(req, "<p><small>Blank fields keep their current value.</small></p>");

    /* Each section below is sent field-by-field, never as one big
     * send_chunk() call -- send_chunk()'s buffer is 700 bytes, and the
     * full rendered length of these forms (literal markup + interpolated
     * values) runs well past that (panel ~820, mqtt ~720, control ~990
     * bytes with realistic values). A single vsnprintf() call that
     * overruns its buffer still NUL-terminates and gets sent via
     * HTTPD_RESP_USE_STRLEN -- silently dropping whatever fell past byte
     * 699, which was exactly the closing `</fieldset><button>Save</button>
     * </form>` on three of the four sections. Same field-by-field pattern
     * send_rule_form() already uses in this file for the same reason. */
    switch (sect) {
    case ATS_SETTINGS_SECT_PANEL:
        send_chunk(req, "<form method=\"POST\" action=\"/settings\"><input type=\"hidden\" name=\"sect\" value=\"panel\">");
        send_chunk(req, "<fieldset><legend>Panel</legend>");
        send_chunk(req, "<label>Address override (blank = auto-detect, 0-3)<input name=\"panel_addr\" value=\"%s\" maxlength=\"1\"></label>",
            cfg->panel_addr_known ? (cfg->panel_addr == 0 ? "0" : cfg->panel_addr == 1 ? "1" : cfg->panel_addr == 2 ? "2" : "3") : "");
        send_chunk(req, "<label>Security password<input name=\"panel_pass\" type=\"password\" maxlength=\"10\"></label>");
        send_chunk(req, "<label>Zone poll interval, seconds (0 = off, min 10)<input name=\"poll_zone_s\" value=\"%u\"></label>",
            cfg->poll_zone_s);
        send_chunk(req, "<label>Area poll interval, seconds (0 = off, min 10)<input name=\"poll_area_s\" value=\"%u\"></label>",
            cfg->poll_area_s);
        send_chunk(req, "<label>Language<select name=\"lang\">"
            "<option value=\"nl\"%s>Nederlands</option><option value=\"en\"%s>English</option></select></label>",
            strcmp(cfg->lang, "nl") == 0 ? " selected" : "", strcmp(cfg->lang, "en") == 0 ? " selected" : "");
        send_chunk(req, "<label><input name=\"clock_sync\" type=\"checkbox\" style=\"width:auto\" %s> "
            "Sync panel clock daily from NTP (writes to the panel)</label>", cfg->clock_sync ? "checked" : "");
        send_chunk(req, "</fieldset>");
        if (send_area_use_fieldset(req, cfg) != ESP_OK) {
            return ESP_FAIL;
        }
        send_chunk(req, "<button type=\"submit\">Save</button></form>");
        break;
    case ATS_SETTINGS_SECT_MQTT:
        send_chunk(req, "<form method=\"POST\" action=\"/settings\"><input type=\"hidden\" name=\"sect\" value=\"mqtt\">");
        send_chunk(req, "<fieldset><legend>MQTT</legend>");
        send_chunk(req, "<label>Broker host<input name=\"mqtt_host\" value=\"%s\" maxlength=\"63\" "
                        "placeholder=\"192.168.1.5 or broker.local\"></label>", mqtt_host_esc);
        send_chunk(req, "<label>Broker port<input name=\"mqtt_port\" value=\"%u\" type=\"number\" "
                        "min=\"1\" max=\"65535\"></label>", (unsigned)cfg->mqtt_port);
        /* style="width:auto" is load-bearing, not decoration: the settings
         * page's CSS sizes inputs to the full field width, which on a
         * checkbox makes it block-level and drops its label onto the next
         * line. Every other checkbox on these pages carries the same
         * override; omitting it here is exactly how this one came out
         * misaligned. */
        send_chunk(req, "<label><input name=\"mqtt_tls\" type=\"checkbox\" style=\"width:auto\" %s> "
                        "Use TLS (mqtts)</label>",
                   cfg->mqtt_tls ? "checked" : "");
        send_chunk(req, "<label>Username<input name=\"mqtt_user\" value=\"%s\" maxlength=\"63\"></label>", mqtt_user_esc);
        send_chunk(req, "<label>Password<input name=\"mqtt_pass\" type=\"password\" maxlength=\"63\"></label>");
        send_chunk(req, "<label>Base topic<input name=\"mqtt_base\" value=\"%s\" maxlength=\"63\"></label>", mqtt_base_esc);
        send_chunk(req, "<label><input name=\"ha_discovery\" type=\"checkbox\" style=\"width:auto\" %s> Home Assistant discovery</label>",
            cfg->ha_discovery ? "checked" : "");
        send_chunk(req, "<label>Discovery prefix (only if your HA uses a non-default one)<input name=\"ha_prefix\" value=\"%s\" maxlength=\"63\"></label>",
            ha_prefix_esc);
        send_chunk(req, "</fieldset><button type=\"submit\">Save</button></form>");
        break;
    case ATS_SETTINGS_SECT_CONTROL:
        send_chunk(req, "<form method=\"POST\" action=\"/settings\"><input type=\"hidden\" name=\"sect\" value=\"control\">");
        send_chunk(req, "<fieldset><legend class=\"err\">Control</legend>");
        send_chunk(req, "<label><input name=\"control_en\" type=\"checkbox\" style=\"width:auto\" %s> "
            "Enable arm/disarm and zone bypass over MQTT</label>", cfg->control_enabled ? "checked" : "");
        send_chunk(req, "<p><small>Anything that can publish to this device's MQTT command topics can arm or disarm the "
            "alarm once this is on -- secure your broker accordingly. See "
            "the MQTT documentation for the control PIN, a second, "
            "optional gate on top of this.</small></p>");
        send_chunk(req, "<label><input name=\"control_output_en\" type=\"checkbox\" style=\"width:auto\" %s> "
            "Enable output control over MQTT</label>", cfg->control_output_enabled ? "checked" : "");
        send_chunk(req, "<p><small>Exposes the outputs listed below to Home Assistant as switches. Independent "
            "of the control PIN above -- anything that can publish to this device's MQTT command topics can "
            "switch an output once this is on.</small></p>");
        {
            /* Comma-separated decimal, regardless of whether the operator typed
             * hex ("0x11") on save -- always renders back the same way, same
             * "normalize on save, don't echo the raw input" precedent as the
             * control users' area list rendering just below this block. */
            char output_list_val[160] = "";
            for (unsigned i = 0; i < cfg->output_count; i++) {
                char n[5];
                snprintf(n, sizeof(n), "%s%u", output_list_val[0] ? "," : "", (unsigned)cfg->output_list[i]);
                strlcat(output_list_val, n, sizeof(output_list_val));
            }
            send_chunk(req, "<label>Output numbers, decimal or hex (e.g. \"1,2,17,0x20\"), comma-separated, "
                "blank = none<input name=\"output_list\" value=\"%s\" placeholder=\"1,2,17,0x20\"></label>",
                output_list_val);
        }
        send_chunk(req, "<label>Output poll interval, seconds (0 = seed once at connect, never repeat)"
            "<input name=\"poll_output_s\" value=\"%u\" inputmode=\"numeric\"></label>", (unsigned)cfg->poll_output_s);
        send_chunk(req, "<p><small>Polling is independent of the checkbox above -- it runs whenever the output "
            "list is non-empty, so the switches' state reflects the panel even with control off.</small></p>");
        send_chunk(req, "<label><input name=\"control_pin_arm\" type=\"checkbox\" style=\"width:auto\" %s> "
            "Require a PIN for arming too (disarm and zone bypass always require one once any user below is set)</label>",
            cfg->control_pin_arm ? "checked" : "");
        send_chunk(req, "<p><small>Up to 5 named PIN codes. Each can be limited to specific areas "
            "(comma-separated, e.g. \"1,3\" -- blank means all areas); this only affects arm/disarm, "
            "not zone bypass. A blank PIN field keeps that user's current code unchanged.</small></p>");
        for (unsigned i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
            char name_esc[ATS_CONTROL_USER_NAME_MAX * 2 + 4];
            html_escape(cfg->control_users[i].name, name_esc, sizeof(name_esc));
            char areas_val[64] = "";
            for (unsigned a = 1; a <= 16; a++) {
                if (cfg->control_users[i].area_mask & (uint16_t)(1u << (a - 1))) {
                    char n[4];
                    snprintf(n, sizeof(n), "%s%u", areas_val[0] ? "," : "", a);
                    strlcat(areas_val, n, sizeof(areas_val));
                }
            }
            send_chunk(req, "<fieldset><legend>User %u%s</legend>", i + 1,
                cfg->control_users[i].pin_hash[0] ? "" : " (unconfigured)");
            send_chunk(req, "<label>Name, up to 10 characters<input name=\"name%u\" value=\"%s\" maxlength=\"10\"></label>",
                i, name_esc);
            send_chunk(req, "<label>PIN, 4-8 digits (blank = keep current)"
                "<input name=\"pin%u\" type=\"password\" inputmode=\"numeric\" maxlength=\"8\"></label>", i);
            send_chunk(req, "<label><input name=\"pin_clear%u\" type=\"checkbox\" style=\"width:auto\"> Clear this user</label>", i);
            send_chunk(req, "<label>Areas allowed to arm/disarm (blank = all)<input name=\"areas%u\" value=\"%s\" placeholder=\"1,2\"></label>",
                i, areas_val);
            send_chunk(req, "</fieldset>");
        }
        send_chunk(req, "</fieldset><button type=\"submit\">Save</button></form>");
        break;
    case ATS_SETTINGS_SECT_DEVICE:
        send_chunk(req, "<form method=\"POST\" action=\"/settings\"><input type=\"hidden\" name=\"sect\" value=\"device\">");
        send_chunk(req, "<fieldset><legend>Device</legend>");
        send_chunk(req, "<label>Device name<input name=\"dev_name\" value=\"%s\" maxlength=\"63\"></label>", dev_name_esc);
        send_chunk(req, "<label>Network name, reachable as &lt;name&gt;.local (letters, digits, hyphens)"
            "<input name=\"hostname\" value=\"%s\" maxlength=\"31\"></label>", hostname_esc);
        send_chunk(req, "<label>Web UI password<input name=\"web_pass\" type=\"password\"></label>");
        send_chunk(req, "</fieldset><button type=\"submit\">Save</button></form>");
        break;
    case ATS_SETTINGS_SECT_WIFI: {
        char ssid_form_esc[ATS_CFG_STR_MAX * 2];
        html_escape(cfg->wifi_ssid, ssid_form_esc, sizeof(ssid_form_esc));
        send_chunk(req, "<form method=\"POST\" action=\"/settings\"><input type=\"hidden\" name=\"sect\" value=\"wifi\">");
        send_chunk(req, "<fieldset><legend>WiFi</legend>");
        send_chunk(req, "<label>Network name (SSID)<input name=\"wifi_ssid\" value=\"%s\" required maxlength=\"63\"></label>",
                   ssid_form_esc);
        send_chunk(req, "<label>Password<input name=\"wifi_pass\" type=\"password\" maxlength=\"63\"></label>");
        send_chunk(req, "<p><small>Leave the password blank to keep the current one. "
                        "If you change the network name and leave it blank, the new network "
                        "is taken to be open (no password).</small></p>");
        send_chunk(req, "<p><small>This applies at the next restart, not immediately. If the device "
                        "cannot join the new network, it reopens its own setup WiFi after a minute "
                        "so you can correct it &mdash; nothing is lost.</small></p>");
#ifdef ATS_BOARD_HAS_ETHERNET
        /* Only offered on a board with a second interface -- disabling WiFi
         * on any other board would leave it with no way back in at all.
         * net_manager.c enforces this too regardless of what's stored, but
         * the option isn't even shown here in the first place. */
        send_chunk(req, "<label><input name=\"wifi_enabled\" type=\"checkbox\" style=\"width:auto\"%s> "
                        "Enable WiFi</label>", cfg->wifi_enabled ? " checked" : "");
        send_chunk(req, "<p><small>Turns the WiFi radio off entirely once saved and restarted. "
                        "Only turn this off once you've confirmed the wired Ethernet connection "
                        "works &mdash; it is the only remaining way to reach this device if you "
                        "do.</small></p>");
#endif
        send_chunk(req, "</fieldset><button type=\"submit\">Save</button></form>");

        /* Its own form, deliberately not a field in the one above: this is a
         * destructive action with a different confirmation, and putting it
         * inside the save form would make Enter-in-a-text-field able to
         * trigger it. Same separation the home page uses for Reboot. */
        send_chunk(req, "<form method=\"POST\" action=\"/wifi-forget\">");
        send_chunk(req, "<fieldset><legend>Forget this network</legend>");
        send_chunk(req, "<p>Clears the stored WiFi network and restarts. The device comes back up "
                        "as its own WiFi access point, where you can sign in with this same "
                        "password and set up a new network.</p>");
        send_chunk(req, "<p>Everything else is kept &mdash; panel settings, MQTT, notification "
                        "rules and your web password. This is not a factory reset.</p>");
        send_chunk(req, "<label><input name=\"confirm\" type=\"checkbox\" style=\"width:auto\" value=\"1\" required> "
                        "I understand the device will leave this network now</label>");
        send_chunk(req, "</fieldset><button type=\"submit\">Forget and restart</button></form>");
        break;
    }
#ifdef ATS_BOARD_HAS_ETHERNET
    /* Only reachable on a board with a second interface -- the nav link
     * above is the only route here, and it's compiled out on any other
     * board. Dead config on such a board regardless (net_manager.c never
     * reads it), but there's no reason to expose a page for it there. */
    case ATS_SETTINGS_SECT_ETHERNET: {
        char ip_esc[32], mask_esc[32], gw_esc[32], dns_esc[32];
        html_escape(cfg->eth_ip, ip_esc, sizeof(ip_esc));
        html_escape(cfg->eth_netmask, mask_esc, sizeof(mask_esc));
        html_escape(cfg->eth_gateway, gw_esc, sizeof(gw_esc));
        html_escape(cfg->eth_dns, dns_esc, sizeof(dns_esc));
        send_chunk(req, "<form method=\"POST\" action=\"/settings\"><input type=\"hidden\" name=\"sect\" value=\"ethernet\">");
        send_chunk(req, "<fieldset><legend>Ethernet</legend>");
        send_chunk(req, "<label><input name=\"eth_dhcp\" type=\"checkbox\" style=\"width:auto\"%s> "
                        "Use DHCP (automatic address)</label>", cfg->eth_dhcp ? " checked" : "");
        send_chunk(req, "<p><small>Leave this on unless you specifically need a fixed address. "
                        "When it's on, the fields below are ignored (your last-saved values stay "
                        "here for convenience if you switch back).</small></p>");
        send_chunk(req, "<label>IP address<input name=\"eth_ip\" value=\"%s\" placeholder=\"192.168.1.50\" maxlength=\"15\"></label>",
                   ip_esc);
        send_chunk(req, "<label>Netmask<input name=\"eth_netmask\" value=\"%s\" placeholder=\"255.255.255.0\" maxlength=\"15\"></label>",
                   mask_esc);
        send_chunk(req, "<label>Gateway<input name=\"eth_gateway\" value=\"%s\" placeholder=\"192.168.1.1\" maxlength=\"15\"></label>",
                   gw_esc);
        send_chunk(req, "<label>DNS server (optional)<input name=\"eth_dns\" value=\"%s\" placeholder=\"192.168.1.1\" maxlength=\"15\"></label>",
                   dns_esc);
        send_chunk(req, "<p><small>IP address, netmask and gateway are all required together when "
                        "DHCP is off. This applies at the next restart, not immediately &mdash; if "
                        "the address is wrong, the device is unreachable over Ethernet until you fix "
                        "it (over WiFi, if still enabled, or from the panel side).</small></p>");
        send_chunk(req, "</fieldset><button type=\"submit\">Save</button></form>");
        break;
    }
#endif
    case ATS_SETTINGS_SECT_UNKNOWN:
    default:
        send_chunk(req, "<p class=\"err\">Unknown settings section.</p>");
        break;
    }

    send_raw_chunk(req, PAGE_TAIL, sizeof(PAGE_TAIL) - 1);
    send_raw_chunk(req, NULL, 0);
    return ESP_OK;
}

/* Titan passthrough gets its own page, proportional to what it
 * actually does -- stops monitoring, MQTT, HA and notifications. */
static const char SERVICE_BODY[] =
    "<fieldset><legend class=\"err\">Service mode</legend>"
    "<p>Turns this device into a transparent serial bridge so Titan can connect directly to the panel "
    "over the network, on port 10001. <b>Monitoring, MQTT, Home Assistant and notifications "
    "are all off while this is on -- the alarm system is not being watched.</b></p>"
    "<p><small>Takes effect immediately (the device reboots). The port only opens about 90 seconds "
    "after that, once the device has confirmed its own panel session is fully closed -- this is the "
    "handover window, not a delay bug. Only one Titan client at a time; the port closes to further "
    "connections once one is accepted. Reverts to normal operation automatically after 60 minutes with "
    "no connection.</small></p>"
    "<form method=\"POST\" action=\"/passthrough\">"
    "<label><input name=\"passthrough_en\" type=\"checkbox\" style=\"width:auto\" required> "
    "I understand the alarm system will not be monitored while this is on</label>"
    "<button type=\"submit\">Turn on</button>"
    "</form></fieldset>";

static esp_err_t send_service_page(httpd_req_t *req, const char *notice)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    send_raw_chunk(req, s_page_head, strlen(s_page_head));
    send_raw_chunk(req, NAV, sizeof(NAV) - 1);
    if (notice) {
        send_chunk(req, "<p class=\"err\">%s</p>", notice);
    }
    send_raw_chunk(req, SERVICE_BODY, sizeof(SERVICE_BODY) - 1);
    send_raw_chunk(req, PAGE_TAIL, sizeof(PAGE_TAIL) - 1);
    send_raw_chunk(req, NULL, 0);
    return ESP_OK;
}

/* Firmware page: running version and the manual upload.
 *
 * No multipart/form-data, because that would need a boundary parser on the
 * device: fetch() with the File object as body sends exactly the image's
 * bytes, which api_ota_post_handler() streams straight to flash. */
static const char FW_SCRIPT[] =
    "<script>"
    "function el(i){return document.getElementById(i);}"
    "function upload(){"
    "var f=el('fw').files[0];"
    "if(!f){el('ustatus').textContent='Choose a file first.';return;}"
    "el('ustatus').textContent='Uploading '+f.name+' ('+f.size+' bytes)...';"
    "fetch('/api/ota',{method:'POST',body:f}).then(function(r){"
    "return r.text().then(function(t){return {ok:r.ok,text:t};});"
    "}).then(function(res){"
    "if(res.ok){rebootCountdown('ustatus');}"
    "else{el('ustatus').textContent='Rejected: '+res.text;}"
    "}).catch(function(e){el('ustatus').textContent='Upload failed: '+e;});"
    "}"
    "function rebootCountdown(id){"
    "var n=30;var iv;"
    "var tick=function(){"
    "el(id).innerHTML='Accepted -- device is rebooting into the new firmware. "
    "Returning to <a href=\"/\">the dashboard</a> in '+n+'s&hellip;';"
    "n--;if(n<0){clearInterval(iv);location.href='/';}"
    "};tick();iv=setInterval(tick,1000);"
    "}"
    "</script>";

static esp_err_t send_firmware_page(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    send_raw_chunk(req, s_page_head, strlen(s_page_head));
    send_raw_chunk(req, NAV, sizeof(NAV) - 1);

    send_chunk(req,
        "<fieldset><legend>Firmware</legend>"
        "<p>Running version: <b>%s</b></p>"
        "</fieldset>",
        ats_ota_running_version());

    send_chunk(req,
        "<fieldset><legend>Install from a file</legend>"
        "<p><small>Manual upload works with no internet access. The device "
        "verifies every image's signature before accepting it and rejects "
        "anything not signed with the same key as the running firmware -- an upload that "
        "fails verification leaves the current firmware running, untouched.</small></p>"
        "<label>Firmware image (.bin)<input type=\"file\" id=\"fw\" accept=\".bin\"></label>"
        "<button type=\"button\" onclick=\"upload()\">Upload and install</button>"
        "<p id=\"ustatus\"></p>"
        "</fieldset>");

    send_raw_chunk(req, FW_SCRIPT, sizeof(FW_SCRIPT) - 1);
    send_raw_chunk(req, PAGE_TAIL, sizeof(PAGE_TAIL) - 1);
    send_raw_chunk(req, NULL, 0);
    return ESP_OK;
}

/* "the dashboard needs a banner while it is active" --
 * implemented as a wholly separate, minimal page rather than a banner
 * bolted onto the home page: settings/status mean nothing while there is no
 * panel session to apply them to, and showing them during a
 * security-sensitive service window (the design's IP-allowlist note) invites
 * confusion, not clarity. This page IS the banner. */
static void send_passthrough_page(httpd_req_t *req)
{
    ats_passthrough_status_t st;
    ats_passthrough_get_status(&st);

    char status_line[192];
    /* Ticks the handover countdown down client-side instead of leaving it a
     * static snapshot that's only correct at render time -- the number
     * itself is just cosmetic (the device's own deadline, not this timer,
     * decides when the port actually opens), so a reload once it reaches 0
     * is what picks up the real state, not the countdown reaching zero. */
    char countdown_script[300];
    countdown_script[0] = '\0';
    /* only offered while the handover
     * window is actually running -- once listening or connected there is
     * nothing left to skip. */
    const char *override_form =
        "<form method=\"POST\" action=\"/passthrough/open\">"
        "<button type=\"submit\">Open port now</button>"
        "<p><small>Skips the rest of the wait above. Only do this if you are certain "
        "no earlier session on this port could still be open on the panel -- "
        "a new client may otherwise inherit it.</small></p>"
        "</form>";
    if (!st.listening) {
        snprintf(status_line, sizeof(status_line),
                 "Closing our own panel session first, so a client can't inherit it -- "
                 "the port opens in about <span id=\"c\">%u</span>s.",
                 (unsigned)st.silence_remaining_s);
        snprintf(countdown_script, sizeof(countdown_script),
            "<script>"
            "var n=%u,el=document.getElementById('c');"
            "var t=setInterval(function(){if(n>0){n--;}if(el){el.textContent=n;}"
            "if(n<=0){clearInterval(t);location.reload();}},1000);"
            "</script>",
            (unsigned)st.silence_remaining_s);
    } else if (st.client_connected) {
        snprintf(status_line, sizeof(status_line), "Titan is connected, from %s.", st.peer_ip);
        override_form = "";
    } else {
        snprintf(status_line, sizeof(status_line),
                 "Listening for Titan. Reverts to normal operation after %u more minute(s) with no connection.",
                 (unsigned)(st.idle_remaining_s / 60));
        override_form = "";
    }

    /* so a Titan session leaves evidence behind on
     * this page instead of "it didn't work" with nothing to go on. Counts
     * only, never payload bytes. */
    char stats_block[480];
    snprintf(stats_block, sizeof(stats_block),
        "<fieldset><legend>Diagnostics</legend>"
        "<p>Connections accepted: %u<br>"
        "Disconnects: %u clean, %u receive error, %u send error (of which %u a send timeout), %u idle<br>"
        "Bytes relayed: %u panel&rarr;client, %u client&rarr;panel</p></fieldset>",
        (unsigned)st.accepts, (unsigned)st.disconnects_clean, (unsigned)st.disconnects_recv_error,
        (unsigned)st.disconnects_send_error, (unsigned)st.send_timeouts, (unsigned)st.disconnects_idle,
        (unsigned)st.bytes_panel_to_client, (unsigned)st.bytes_client_to_panel);

    char buf[2400]; /* was 1536, then 2100 -- the countdown script added ~250 bytes */
    int n = snprintf(buf, sizeof(buf),
        "%s"
        "<p style=\"background:#b00020;color:#fff;padding:0.8em;border-radius:4px\">"
        "<b>TITAN PASSTHROUGH ACTIVE</b><br>"
        "No panel monitoring, no MQTT, no Home Assistant and no notifications "
        "while this is on. The alarm system is not being watched.</p>"
        "<fieldset><legend>Status</legend><p>%s</p>%s%s</fieldset>"
        "%s"
        "<form method=\"POST\" action=\"/passthrough\">"
        "<button type=\"submit\">Turn off and resume normal operation</button>"
        "</form>"
        "<p><small>Turning this off reboots the device, re-logs in to the panel and "
        "re-runs discovery -- any changes Titan made (zone names, programming) are "
        "picked up fresh.</small></p>"
        "%s",
        s_page_head, status_line, countdown_script, override_form, stats_block, PAGE_TAIL);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, buf, n > 0 && (size_t)n < sizeof(buf) ? n : HTTPD_RESP_USE_STRLEN);
}

/* ---- handlers ---- */

static esp_err_t root_get_handler(httpd_req_t *req)
{
    ats_config_t *cfg = ats_web_server_config();
    if (!is_provisioned(cfg)) {
        send_setup_page(req, NULL);
        return ESP_OK;
    }
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }
    if (cfg->passthrough_enabled) {
        send_passthrough_page(req);
        return ESP_OK;
    }
    return send_home_page(req, NULL);
}

/* GET /settings?p=panel|mqtt|control|device: one route, one
 * handler, the section is a query parameter, matched the same way
 * /api/log's ?since=/?format= already are in this codebase. An
 * unrecognised/missing `p` re-renders with an error rather than guessing a
 * default section. */
/* the design's "areas in use" checkboxes. The derivation (areas that have at least
 * one zone assigned) is computed here from the zone rows rather than asked of
 * the model, so this needs no new provider field, and it is emitted as a
 * hidden input so web_settings.c resolves the operator's choice against the
 * derivation they actually saw -- see apply_area_use()'s own comment.
 *
 * Rendered as effective state (derivation plus stored overrides), so an
 * untouched install shows exactly the areas the panel really uses and the
 * operator ticks nothing. */
static esp_err_t send_area_use_fieldset(httpd_req_t *req, const ats_config_t *cfg)
{
    uint16_t derived = 0;
    unsigned zone_rows = 0;
    for (unsigned i = 0; s_state.zone_at != NULL; i++) {
        ats_web_zone_row_t z;
        if (!s_state.zone_at(s_state.ctx, i, &z)) {
            break;
        }
        derived |= z.area_mask;
        zone_rows++;
    }

    send_chunk(req, "<fieldset><legend>Areas in use</legend>");
    if (zone_rows == 0) {
        /* No discovery yet: every box would render unticked, which reads as
         * "nothing is in use" rather than "nothing is known". Say so instead. */
        send_chunk(req, "<p>Available once the panel has been discovered.</p></fieldset>");
        return ESP_OK;
    }

    send_chunk(req, "<p>Ticked areas are polled and appear in Home Assistant. "
                     "A factory-reset panel fills in all sixteen area names, so names cannot tell a "
                     "configured area from an unused slot &mdash; these boxes start from which areas "
                     "actually have zones assigned. Change one only where that is wrong; areas you "
                     "leave alone keep following the panel if it is reprogrammed.</p>");
    send_chunk(req, "<input type=\"hidden\" name=\"area_derived\" value=\"%u\">", (unsigned)derived);

    char names[16][40];
    memset(names, 0, sizeof(names));
    for (unsigned i = 0; s_state.area_at != NULL; i++) {
        ats_web_area_row_t a;
        if (!s_state.area_at(s_state.ctx, i, &a)) {
            break;
        }
        if (a.number >= 1 && a.number <= 16) {
            strlcpy(names[a.number - 1], a.name, sizeof(names[0]));
        }
    }

    uint16_t effective = (uint16_t)((derived | cfg->area_force_on) & (uint16_t)~cfg->area_force_off);
    for (unsigned n = 1; n <= 16; n++) {
        char esc[80];
        html_escape(names[n - 1][0] ? names[n - 1] : "", esc, sizeof(esc));
        send_chunk(req, "<label><input name=\"area%u\" type=\"checkbox\" style=\"width:auto\"%s> %u %s</label>",
                   n, (effective & (uint16_t)(1u << (n - 1))) ? " checked" : "", n, esc);
    }
    send_chunk(req, "</fieldset>");
    return ESP_OK;
}

static esp_err_t settings_get_handler(httpd_req_t *req)
{
    ats_config_t *cfg = ats_web_server_config();
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    char query[32] = "";
    httpd_req_get_url_query_str(req, query, sizeof(query));
    char p[16];
    form_get(query, "p", p, sizeof(p));
    ats_settings_section_t sect = ats_settings_section_from_str(p);

    return send_settings_page(req, cfg, sect, NULL,
                              sect == ATS_SETTINGS_SECT_UNKNOWN ? "Choose a settings section." : NULL);
}

/* POST /settings -- the design's sectioned dispatch. Replaces POST /config.
 * Fails closed: a missing/unrecognised `sect` (or a validation failure
 * within the named section) re-renders with an error and changes nothing
 * at all -- ats_settings_apply_section() (web_settings.c, host-tested by
 * test_web_sections.c) guarantees `cfg` is untouched whenever it returns
 * false, this handler only has to not call ats_config_save() in that case. */
static esp_err_t settings_post_handler(httpd_req_t *req)
{
    ats_config_t *cfg = ats_web_server_config();
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    /* 1536, not 1024: the control section alone now carries up to
     * ATS_CONTROL_MAX_USERS (5) x {name, pin, pin_clear, areas} fields. */
    char body[1536];
    if (!read_body(req, body, sizeof(body))) {
        return send_settings_page(req, cfg, ATS_SETTINGS_SECT_UNKNOWN, NULL,
                                  "Request too large or malformed.");
    }

    char sect_field[16];
    form_get(body, "sect", sect_field, sizeof(sect_field));
    ats_settings_section_t sect = ats_settings_section_from_str(sect_field);

    ats_settings_secrets_t secrets;
    const char *error = NULL;
    if (!ats_settings_apply_section(sect, body, cfg, &secrets, &error)) {
        return send_settings_page(req, cfg, sect, NULL, error ? error : "Nothing was changed.");
    }

    /* The two secrets that need real randomness to hash -- validated inside
     * ats_settings_apply_section() already, this only does the ESP-IDF-only
     * part it couldn't (web_server.h, esp_fill_random). */
    if (sect == ATS_SETTINGS_SECT_DEVICE && secrets.web_pass[0] != '\0') {
        ats_web_set_password(cfg, secrets.web_pass);
    }
    if (sect == ATS_SETTINGS_SECT_CONTROL) {
        for (unsigned i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
            if (secrets.control_pin_clear[i]) {
                ats_web_clear_control_user(cfg, i);
            } else if (secrets.control_pin[i][0] != '\0') {
                ats_web_set_control_user_pin(cfg, i, secrets.control_pin[i]);
            }
        }
        if (!ats_config_save_control_users(cfg->control_users)) {
            ESP_LOGE(TAG, "ats_config_save_control_users failed");
        }
    }

    if (!ats_config_save(cfg)) {
        ESP_LOGE(TAG, "ats_config_save failed");
    }
    /* The display name is baked into every page's <title> and heading,
 * and s_page_head was built exactly once at registration --
     * so a renamed device stored the new name correctly and was then
     * contradicted by the very page reporting "Saved.", which reads as the
     * name not having been saved at all. Rebuilt here rather than per
     * request: esp_http_server runs every handler from one task, so there
     * is no concurrent reader to race with, and this costs one snprintf per
     * save instead of one per page view. */
    if (sect == ATS_SETTINGS_SECT_DEVICE) {
        build_page_head(cfg);
    }
    if (ats_settings_section_needs_reboot(sect)) {
        s_reboot_pending = true;
    }
    return send_settings_page(req, cfg, sect, "Saved.", NULL);
}

/* GET /service. */
static esp_err_t service_get_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }
    return send_service_page(req, NULL);
}

/* POST /passthrough: entering or leaving passthrough
 * mode is always a reboot, never a live suspend, and always immediate (no
 * "changes take effect after a reboot you trigger separately" the way the
 * main /config form works) -- the design's handover window only does its job if
 * the reboot happens the instant the box is ticked, with nothing else
 * queued first. A missing/absent checkbox field (send_passthrough_page()'s
 * turn-off form has none) is exactly "off", same convention as every other
 * checkbox in this file. */
static esp_err_t passthrough_post_handler(httpd_req_t *req)
{
    ats_config_t *cfg = ats_web_server_config();
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    char body[64];
    read_body(req, body, sizeof(body)); /* tolerate empty/short body -- the turn-off form sends none */

    char en[8];
    form_get(body, "passthrough_en", en, sizeof(en));
    bool enable = (strcmp(en, "on") == 0);
    cfg->passthrough_enabled = enable;
    if (!ats_config_save(cfg)) {
        ESP_LOGE(TAG, "ats_config_save failed for the passthrough toggle");
    }

    /* Countdown + auto-redirect to "/" -- same reasoning and the same 20s as
     * reboot_post_handler()'s own: this reboot doesn't change the device's
     * network config either way (unlike send_provisioning_result_page()'s
     * SoftAP-to-station transition, which still must NOT get this). "/"
     * lands on the right page either way once the reboot completes --
     * root_get_handler() already branches on the (now-saved)
     * passthrough_enabled itself, showing send_passthrough_page() after
     * enabling and the normal dashboard after disabling. */
    char buf[1200]; /* was 900 -- the countdown/redirect script added ~290 bytes */
    int n = snprintf(buf, sizeof(buf),
        "%s<p class=\"ok\">Titan passthrough is turning %s.</p>"
        "<p>The device is restarting now.%s</p>"
        "<p>Returning to <a href=\"/\">the dashboard</a> in <span id=\"c\">20</span>s&hellip;</p>"
        "<script>"
        "var n=20,el=document.getElementById('c');"
        "var t=setInterval(function(){n--;if(el){el.textContent=n;}if(n<=0){clearInterval(t);location.href='/';}},1000);"
        "</script>"
        "%s",
        s_page_head, enable ? "on" : "off",
        enable ? " Give it about 90 seconds after it reconnects to your network before pointing "
                 "Titan at it -- the device holds the port closed that long to make sure its own "
                 "panel session is fully closed first."
               : " It will resume normal monitoring once it reconnects to the panel.",
        PAGE_TAIL);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, buf, n > 0 && (size_t)n < sizeof(buf) ? n : HTTPD_RESP_USE_STRLEN);

    xTaskCreate(reboot_task, "reboot", 2048, NULL, 2, NULL);
    return ESP_OK;
}

/* POST /passthrough/open, the operator
 * override for the handover window. No reboot, no NVS write: this only
 * cuts short a wait already in progress inside the running passthrough
 * task, so re-rendering the same banner page (now showing the updated
 * status) is the whole response. Guarded on `passthrough_enabled` even
 * though the button is never rendered otherwise (send_passthrough_page()'s
 * own `override_form` logic) -- a stray POST while not in passthrough mode
 * should be inert, not act on a task that was never started. */
static esp_err_t passthrough_open_post_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }
    if (ats_web_server_config()->passthrough_enabled) {
        ats_passthrough_open_now();
    }
    send_passthrough_page(req);
    return ESP_OK;
}

static esp_err_t setup_post_handler(httpd_req_t *req)
{
    ats_config_t *cfg = ats_web_server_config();
    if (is_provisioned(cfg)) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "already provisioned -- use the dashboard");
        return ESP_OK;
    }

    char body[1024];
    if (!read_body(req, body, sizeof(body))) {
        send_setup_page(req, "Request too large or malformed.");
        return ESP_OK;
    }

    char ssid[ATS_CFG_STR_MAX], pass[ATS_CFG_STR_MAX], panel_pass[16];
    char lang[8], web_pass[ATS_CFG_STR_MAX], web_pass_confirm[ATS_CFG_STR_MAX];
    form_get(body, "wifi_ssid", ssid, sizeof(ssid));
    form_get(body, "wifi_pass", pass, sizeof(pass));
    form_get(body, "panel_pass", panel_pass, sizeof(panel_pass));
    form_get(body, "lang", lang, sizeof(lang));
    form_get(body, "web_pass", web_pass, sizeof(web_pass));
    form_get(body, "web_pass_confirm", web_pass_confirm, sizeof(web_pass_confirm));

    if (ssid[0] == '\0') {
        send_setup_page(req, "A WiFi network name is required.");
        return ESP_OK;
    }
    if (panel_pass[0] != '\0' && !is_all_digits(panel_pass, 10)) {
        send_setup_page(req, "The panel password must be exactly 10 digits.");
        return ESP_OK;
    }
    if (strcmp(lang, "nl") != 0 && strcmp(lang, "en") != 0) {
        send_setup_page(req, "Choose a language.");
        return ESP_OK;
    }
    if (strlen(web_pass) < 4) {
        send_setup_page(req, "The web UI password must be at least 4 characters.");
        return ESP_OK;
    }
    if (strcmp(web_pass, web_pass_confirm) != 0) {
        send_setup_page(req, "Passwords do not match.");
        return ESP_OK;
    }

    strlcpy(cfg->wifi_ssid, ssid, sizeof(cfg->wifi_ssid));
    strlcpy(cfg->wifi_pass, pass, sizeof(cfg->wifi_pass));
    if (panel_pass[0] != '\0') {
        strlcpy(cfg->panel_pass, panel_pass, sizeof(cfg->panel_pass));
    }
    strlcpy(cfg->lang, lang, sizeof(cfg->lang));
    ats_web_set_password(cfg, web_pass);

    if (!ats_config_save(cfg)) {
        ESP_LOGE(TAG, "ats_config_save failed during setup");
    }

    send_provisioning_result_page(req);
    xTaskCreate(reboot_task, "reboot", 2048, NULL, 2, NULL);
    return ESP_OK;
}


static esp_err_t status_get_handler(httpd_req_t *req)
{
    ats_config_t *cfg = ats_web_server_config();
    void *ctx = s_status.ctx;
    char ap_ssid[24];
    ats_net_get_ap_ssid(ap_ssid, sizeof(ap_ssid));

    char json[1400]; /* was 640, then 896, then 1150 -- the seven
                      * passthrough counters added ~230 bytes, the seven panel-link
                      * counters below (2026-08-20) another ~220 */
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, json, sizeof(json));
    ats_json_appendf(&jb, "{\"provisioned\":%s,", is_provisioned(cfg) ? "true" : "false");
    ats_json_appendf(&jb, "\"hostname\":\"%s\",", cfg->hostname);
    ats_json_appendf(&jb, "\"panel_state\":\"%s\",", s_status.panel_state_name(ctx));
    ats_json_appendf(&jb, "\"panel_ready\":%s,", s_status.panel_ready(ctx) ? "true" : "false");
    ats_json_appendf(&jb, "\"zone_count\":%u,\"area_count\":%u,", s_status.zone_count(ctx), s_status.area_count(ctx));
    ats_json_appendf(&jb, "\"fw_version\":\"%s\",", s_status.fw_version(ctx));
    ats_json_appendf(&jb, "\"mqtt_connected\":%s,", s_status.mqtt_connected(ctx) ? "true" : "false");
    ats_json_appendf(&jb, "\"wifi_up\":%s,\"ap_active\":%s,", ats_net_is_up() ? "true" : "false",
                      ats_net_is_ap_active() ? "true" : "false");
    ats_json_appendf(&jb, "\"ap_ssid\":\"%s\",", ap_ssid);
    /* Panel-link health (link/ats_uart.h). Counts only, never a payload byte,
     * so this ships unconditionally -- the panel link is
     * the product's main feature and a marginal RS232 line must be readable
     * off a shipped image, not only a diagnostics build. */
    ats_uart_link_stats_t link;
    ats_uart_get_link_stats(&link);
    ats_json_appendf(&jb,
        "\"link\":{\"frame_errors\":%u,\"parity_errors\":%u,\"breaks\":%u,"
        "\"fifo_overflows\":%u,\"buffer_full\":%u,\"crc_errors\":%u,"
        "\"rx_queue_drops\":%u},",
        (unsigned)link.frame_errors, (unsigned)link.parity_errors, (unsigned)link.breaks,
        (unsigned)link.fifo_overflows, (unsigned)link.buffer_full, (unsigned)link.crc_errors,
        (unsigned)link.rx_queue_drops);
    /* the design's "/api/status field" -- always present so a script
     * doesn't need two shapes of this response; the nested object only when
     * actually active (mirrors panel_state's own "PASSTHROUGH" placeholder
     * from main.c's stub status provider, which covers this handler's
     * fields above regardless of mode). */
    ats_json_appendf(&jb, "\"passthrough_enabled\":%s", cfg->passthrough_enabled ? "true" : "false");
    if (cfg->passthrough_enabled) {
        ats_passthrough_status_t pst;
        ats_passthrough_get_status(&pst);
        ats_json_appendf(&jb, ",\"passthrough\":{\"listening\":%s,\"client_connected\":%s,",
                          pst.listening ? "true" : "false", pst.client_connected ? "true" : "false");
        ats_json_appendf(&jb, "\"peer_ip\":\"%s\",\"silence_remaining_s\":%u,\"idle_remaining_s\":%u,",
                          pst.peer_ip, (unsigned)pst.silence_remaining_s, (unsigned)pst.idle_remaining_s);
        /* same counts as the passthrough banner
         * page, never payload bytes. */
        ats_json_appendf(&jb,
            "\"accepts\":%u,\"disconnects_clean\":%u,\"disconnects_recv_error\":%u,"
            "\"disconnects_send_error\":%u,\"send_timeouts\":%u,\"disconnects_idle\":%u,"
            "\"bytes_panel_to_client\":%u,\"bytes_client_to_panel\":%u}",
            (unsigned)pst.accepts, (unsigned)pst.disconnects_clean, (unsigned)pst.disconnects_recv_error,
            (unsigned)pst.disconnects_send_error, (unsigned)pst.send_timeouts, (unsigned)pst.disconnects_idle,
            (unsigned)pst.bytes_panel_to_client, (unsigned)pst.bytes_client_to_panel);
    }
    ats_json_appendf(&jb, "}");
    size_t len = ats_json_buf_finish(&jb);

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_send(req, json, len > 0 ? len : HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* True if any of the 5 control users has a PIN set -- replaces the old
 * single control_pin_hash[0] check, same "hash present" test per slot. */
static bool any_control_user_set(const ats_config_t *cfg)
{
    for (unsigned i = 0; i < ATS_CONTROL_MAX_USERS; i++) {
        if (cfg->control_users[i].pin_hash[0] != '\0') {
            return true;
        }
    }
    return false;
}

static esp_err_t config_get_handler(httpd_req_t *req)
{
    ats_config_t *cfg = ats_web_server_config();
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    char json[1100]; /* was 832, then 960, then 1000 -- control_pin_set/control_pin_arm,
                       * control_output_enabled, then output_list/poll_output_s (up to 32 output
                       * numbers), added a little headroom each time */
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, json, sizeof(json));
    ats_json_appendf(&jb, "{\"dev_name\":\"%s\",\"hostname\":\"%s\",", cfg->dev_name, cfg->hostname);
    ats_json_appendf(&jb, "\"wifi_ssid\":\"%s\",\"wifi_pass\":\"%s\",", cfg->wifi_ssid,
                      cfg->wifi_pass[0] ? "********" : "");
    /* Always present, single shape regardless of board -- true unconditionally
     * on one without a second interface, since that's what's actually
     * enforced (net_manager.h), not merely what's stored. */
    ats_json_appendf(&jb, "\"wifi_enabled\":%s,", cfg->wifi_enabled ? "true" : "false");
    ats_json_appendf(&jb, "\"panel_addr_known\":%s,\"panel_addr\":%u,", cfg->panel_addr_known ? "true" : "false",
                      cfg->panel_addr);
    ats_json_appendf(&jb, "\"panel_pass\":\"********\",");
    ats_json_appendf(&jb, "\"poll_zone_s\":%u,\"poll_area_s\":%u,", cfg->poll_zone_s, cfg->poll_area_s);
    ats_json_appendf(&jb, "\"lang\":\"%s\",\"clock_sync\":%s,", cfg->lang, cfg->clock_sync ? "true" : "false");
    ats_json_appendf(&jb, "\"control_enabled\":%s,", cfg->control_enabled ? "true" : "false");
    /* redaction: never the hash, just whether one is set -- same
     * shape as panel_pass/mqtt_pass above. */
    ats_json_appendf(&jb, "\"control_pin_set\":%s,\"control_pin_arm\":%s,",
                      any_control_user_set(cfg) ? "true" : "false", cfg->control_pin_arm ? "true" : "false");
    ats_json_appendf(&jb, "\"control_output_enabled\":%s,", cfg->control_output_enabled ? "true" : "false");
    {
        char output_list_val[160] = "";
        for (unsigned i = 0; i < cfg->output_count; i++) {
            char n[5];
            snprintf(n, sizeof(n), "%s%u", output_list_val[0] ? "," : "", (unsigned)cfg->output_list[i]);
            strlcat(output_list_val, n, sizeof(output_list_val));
        }
        ats_json_appendf(&jb, "\"output_list\":\"%s\",\"poll_output_s\":%u,", output_list_val, cfg->poll_output_s);
    }
    ats_json_appendf(&jb, "\"mqtt_host\":\"%s\",\"mqtt_port\":%u,\"mqtt_tls\":%s,", cfg->mqtt_host,
                     (unsigned)cfg->mqtt_port, cfg->mqtt_tls ? "true" : "false");
    ats_json_appendf(&jb, "\"mqtt_user\":\"%s\",\"mqtt_pass\":\"%s\",",
                      cfg->mqtt_user, cfg->mqtt_pass[0] ? "********" : "");
    ats_json_appendf(&jb, "\"mqtt_base\":\"%s\",\"ha_discovery\":%s,", cfg->mqtt_base,
                      cfg->ha_discovery ? "true" : "false");
    ats_json_appendf(&jb, "\"ha_prefix\":\"%s\"}", cfg->ha_prefix);
    size_t len = ats_json_buf_finish(&jb);

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_send(req, json, len > 0 ? len : HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* ---- live status page ---- */

static int64_t web_now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* far enough in the past that the very first click never rate-limits. */
static int64_t s_last_poll_click_ms = -(ATS_ZONE_STALE_AFTER_S * 1000LL);

#define ATS_POLL_NOW_RATE_LIMIT_MS 10000

/* /status: "Static markup + inline JS; no state rendered
 * server-side except the header" -- unlike the home page's Connection
 * block (rendered once per request from a snapshot), everything here is
 * populated client-side from GET /api/state on a 2s poll, so the table can
 * refresh without a reload (which would re-run Basic auth and scroll back
 * to the top). Filter chips are client-side only, no refetch. */
static const char STATUS_BODY[] =
    "<h2>Zones and areas</h2>"
    "<p id=\"warn\" class=\"err\" style=\"display:none\"></p>"
    "<fieldset id=\"conn\"><legend>Connection</legend><p>Loading&hellip;</p></fieldset>"
    "<p><button type=\"button\" id=\"pollbtn\" onclick=\"pollNow()\">Check zones and areas now</button> "
    "<span id=\"pollmsg\"></span> "
    "<button type=\"button\" id=\"pausebtn\" onclick=\"togglePause()\">Pause</button></p>"
    "<p><button type=\"button\" id=\"clearlatchbtn\" onclick=\"clearLatch()\">Clear latched alarms</button> "
    "<span id=\"clearlatchmsg\"></span></p>"
    "<fieldset><legend>Areas</legend><div id=\"areas\">Loading&hellip;</div></fieldset>"
    "<p id=\"testalarmmsg\"></p>"
    "<p>Filter: <button type=\"button\" onclick=\"setFilter('all')\">All</button> "
    "<button type=\"button\" onclick=\"setFilter('open')\">Open</button> "
    "<button type=\"button\" onclick=\"setFilter('alarm')\">Alarm</button> "
    "<button type=\"button\" onclick=\"setFilter('bypassed')\">Bypassed</button> "
    "<button type=\"button\" onclick=\"setFilter('unreported')\">Not reporting</button></p>"
    "<fieldset><legend>Zones</legend><div id=\"zones\">Loading&hellip;</div></fieldset>"
    "<fieldset><legend>Last event</legend><div id=\"last-event\">-</div></fieldset>"
    "<script>"
    "var paused=false,filter='all',lastData=null,failCount=0,pollClickTs=0;"
    "function esc(s){var d=document.createElement('div');d.textContent=s;return d.innerHTML;}"
    "function fmtDur(s){if(!(s>0))s=0;var d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60),x=Math.floor(s%60);"
    "function p(n){return(n<10?'0':'')+n;}"
    "return(d>0?d+'d ':'')+p(h)+':'+p(m)+':'+p(x);}"
    "function fmtAge(s){if(s<0)return'never';if(s<60)return s+'s ago';if(s<3600)return Math.floor(s/60)+'m ago';return Math.floor(s/3600)+'h ago';}"
    "function renderConn(d){"
    "var h='<p>Panel: <b title=\"'+esc(d.link.state)+'\">'+esc(d.link.state_text)+'</b>, address '+d.link.addr+(d.link.addr_auto?' (auto-detected)':' (set manually)')+'</p>';"
    "h+='<p>Connected '+fmtDur(d.link.in_state_s)+', '+d.link.reconnects+' reconnect(s) since boot';"
    "if(d.link.backoff_s>0){h+=', retrying in '+d.link.backoff_s+'s';}"
    "h+='</p>';"
    "if(d.link.last_rx_s>=0){h+='<p>Last heard from panel: '+fmtAge(d.link.last_rx_s)+'</p>';}"
    /* Only rendered when something is actually wrong -- a healthy link adds
     * no line at all, so this cannot become background noise the reader
     * learns to skip. */
    "var e=d.link.errors;if(e){var parts=[];"
    "if(e.frame)parts.push(e.frame+' framing');"
    "if(e.parity)parts.push(e.parity+' parity');"
    "if(e.breaks)parts.push(e.breaks+' break');"
    "if(e.overflow)parts.push(e.overflow+' overflow');"
    "if(e.buffer_full)parts.push(e.buffer_full+' buffer-full');"
    "if(e.crc)parts.push(e.crc+' CRC');"
    "if(e.queue_drops)parts.push(e.queue_drops+' queue-drop');"
    "if(parts.length){h+='<p class=\"err\">Panel link errors since boot: '+parts.join(', ')+'</p>';}}"
    "h+='<p>MQTT: '+(d.mqtt.connected?'connected':'not connected')+' to '+esc(d.mqtt.host||'(not configured)')+'</p>';"
    /* One line per interface present, mirroring render_connection_block()'s
     * server-rendered version of this same block exactly -- these two had
     * silently drifted apart once before (v0.68.0), and the initial page
     * load being server-rendered is what hid it, so keep them edited
     * together. */
    "var nh='<p>Network:';"
    "function ifLine(o,name,active,extra){"
    "if(!o||!o.present)return '';"
    "var l='<br>&nbsp;'+name+': '+(o.up?esc(o.ip||'-'):'not connected');"
    "if(o.up)l+=', gateway '+esc(o.gw||'-')+(extra||'');"
    "if(active)l+=' <b>(active)</b>';"
    "return l;}"
    "nh+=ifLine(d.net.eth,'Ethernet',d.net.iface=='ethernet','');"
    "nh+=ifLine(d.net.wifi,'WiFi',d.net.iface=='wifi',', '+esc(d.net.ssid||'(unknown SSID)')+', RSSI '+d.net.rssi+' dBm');"
    "if((!d.net.eth||!d.net.eth.present)&&(!d.net.wifi||!d.net.wifi.present))nh+=' no interface started';"
    "h+=nh+'</p>';"
    "h+='<p>Device uptime '+fmtDur(d.dev.uptime_s)+', firmware '+esc(d.dev.version)+', free heap '+d.dev.heap+' (min '+d.dev.heap_min+')</p>';"
    "document.getElementById('conn').innerHTML='<legend>Connection</legend>'+h;"
    "}"
    "function zoneRowVisible(z){"
    "if(filter=='all')return true;"
    "if(filter=='open')return z.state=='open';"
    "if(filter=='alarm')return z.alarm;"
    "if(filter=='bypassed')return z.bypassed;"
    "if(filter=='unreported')return!z.reports;"
    "return true;"
    "}"
    "function renderAreas(areas){"
    "var h='<table><tr><th>#</th><th>Name</th><th>State</th><th>Age</th><th></th></tr>';"
    "areas.forEach(function(a){"
    /* `arming` must outrank `armed` here for the same reason it does on MQTT:
 * bit 7 is set for the whole exit delay, so showing "armed" while
     * the exit delay runs tells the installer the building is secured when it
     * is still walkable. */
    "h+='<tr><td>'+a.n+'</td><td>'+esc(a.name)+'</td><td>'+(a.armed?(a.exit_time?'arming':'armed'):'disarmed')+(a.alarm?' <b class=\"err\">ALARM</b>':'')+'</td><td>'+fmtAge(a.age_s)+'</td>"
    "<td><button type=\"button\" id=\"testalarmbtn'+a.n+'\" title=\"Simulate an alarm for this area (test)\" onclick=\"testAlarm('+a.n+')\">&#9888;&#65039;</button></td></tr>';"
    "});"
    "document.getElementById('areas').innerHTML=h+'</table>';"
    "}"
    /* Status page's per-area "Simulate alarm" test button -- confirm() is
     * the only "are you sure", matching the message the user asked for:
     * it names what will happen (a real alarm event on MQTT/HA, notify
     * rules may fire) before anything is sent. area.n is a server-supplied
     * integer (never attacker text), interpolated the same way renderAreas
     * already does -- no new trust boundary. */
    "function testAlarm(n){"
    "var name='area '+n,areas=(lastData&&lastData.areas)||[];"
    "for(var i=0;i<areas.length;i++){if(areas[i].n==n){name=areas[i].name;break;}}"
    "if(!window.confirm('Simulate an alarm for '+name+' (area '+n+')?\\n\\n"
    "This publishes a real alarm event on MQTT and Home Assistant -- the same "
    "path a real intrusion would use -- and can trigger any notification "
    "rules you have configured (email, webhook, etc). Use this only to test "
    "your alerting.\\n\\nContinue?')){return;}"
    "var btn=document.getElementById('testalarmbtn'+n);"
    "if(btn){btn.disabled=true;}"
    "document.getElementById('testalarmmsg').textContent='';"
    "fetch('/api/test-alarm',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
    "body:'area='+encodeURIComponent(n)}).then(function(r){return r.json();}).then(function(d){"
    "if(btn){btn.disabled=false;}"
    "document.getElementById('testalarmmsg').textContent=d.queued"
    "?('Test alarm queued for '+name+'.'):('Test alarm not sent: '+d.reason+'.');"
    "}).catch(function(){"
    "if(btn){btn.disabled=false;}"
    "document.getElementById('testalarmmsg').textContent='Test alarm not sent: network error.';"
    "});"
    "}"
    /* "Clear latched alarms" (build plan D9) -- the confirm() text is explicit
     * that this is a local display correction, never a panel action, so it
     * can never be mistaken for an alarm reset on the panel itself. */
    "function clearLatch(){"
    "if(!window.confirm('Clear the bridge\\'s own record of which zones are in alarm?\\n\\n"
    "This does NOT reset anything on the panel -- use this only if a zone shows "
    "an alarm the panel no longer has.\\n\\nContinue?')){return;}"
    "var btn=document.getElementById('clearlatchbtn');"
    "if(btn){btn.disabled=true;}"
    "document.getElementById('clearlatchmsg').textContent='';"
    "fetch('/api/clear-latch',{method:'POST'}).then(function(r){return r.json();}).then(function(d){"
    "if(btn){btn.disabled=false;}"
    "document.getElementById('clearlatchmsg').textContent=d.queued?'Cleared.':('Not cleared: '+d.reason+'.');"
    "}).catch(function(){"
    "if(btn){btn.disabled=false;}"
    "document.getElementById('clearlatchmsg').textContent='Not cleared: network error.';"
    "});"
    "}"
    "function renderZones(zones,areas){"
    "var areaName={};areas.forEach(function(a){areaName[a.n]=a.name;});"
    "var h='<table><tr><th>#</th><th>Name</th><th>State</th><th>Flags</th><th>Reporting</th><th>Freshness</th><th>Areas</th></tr>';"
    "zones.forEach(function(z){"
    "if(!zoneRowVisible(z))return;"
    "var flags=[];if(z.alarm)flags.push('alarm');if(z.bypassed)flags.push('bypassed');if(z.tamper)flags.push('tamper');"
    "var areaNames=(z.areas||[]).map(function(n){return areaName[n]||n;}).join(', ');"
    "if((z.areas||[]).length>1){areaNames+=' (common area)';}"
    "var fresh=z.source=='event'?'live':z.source=='poll'?'polled '+fmtAge(z.age_s):z.source=='seed'?'boot seed, '+fmtAge(z.age_s):'unknown';"
    "h+='<tr><td>'+z.n+'</td><td>'+esc(z.name)+'</td><td>'+esc(z.state)+'</td><td>'+esc(flags.join(' '))+'</td>"
    "<td>'+(z.reports?'reports itself':'polled')+'</td><td>'+esc(fresh)+'</td><td>'+esc(areaNames)+'</td></tr>';"
    "});"
    "document.getElementById('zones').innerHTML=h+'</table>';"
    "}"
    "function renderWarn(zones,pollZoneS){"
    "var el=document.getElementById('warn');"
    "if(pollZoneS>0){el.style.display='none';return;}"
    "var n=zones.filter(function(z){return!z.reports;}).length;"
    "if(n==0){el.style.display='none';return;}"
    "el.textContent=n+' zone(s) can neither report themselves nor are being polled. Their state below is what was read at startup and has not been checked since. Either set \\'Druk ingang af als verstoord\\' on those zones at the keypad, or set a zone poll interval.';"
    "el.style.display='';"
    "}"
    "function renderLastEvent(e){"
    "if(!e){document.getElementById('last-event').textContent='(none yet)';return;}"
    "var t=esc(e.name);"
    "if(e.area)t+=', area '+e.area;"
    "if(e.zone)t+=', zone '+e.zone;"
    "if(e.user>=0)t+=', user '+e.user;"
    "t+=', '+esc(e.ts);"
    "document.getElementById('last-event').textContent=t;"
    "}"
    "function render(d){"
    "lastData=d;"
    "renderConn(d);"
    "renderAreas(d.areas);"
    "renderZones(d.zones,d.areas);"
    "renderWarn(d.zones,d.link.poll_zone_s||0);"
    "renderLastEvent(d.last_event);"
    "if(pollClickTs && (d.zones||[]).some(function(z){return z.age_s*1000<=(Date.now()-pollClickTs)+3000;})){"
    "document.getElementById('pollbtn').disabled=false;document.getElementById('pollbtn').textContent='Check zones and areas now';pollClickTs=0;"
    "}"
    "}"
    "function setFilter(f){filter=f;if(lastData){renderZones(lastData.zones,lastData.areas);}}"
    "function togglePause(){paused=!paused;document.getElementById('pausebtn').textContent=paused?'Resume':'Pause';}"
    "function poll(){"
    "if(paused||document.hidden){setTimeout(poll,2000);return;}"
    "fetch('/api/state').then(function(r){return r.json();}).then(function(d){render(d);failCount=0;setTimeout(poll,2000);})"
    ".catch(function(){failCount++;setTimeout(poll,Math.min(10000,2000+failCount*2000));});"
    "}"
    "function pollNow(){"
    "var btn=document.getElementById('pollbtn');btn.disabled=true;btn.textContent='Checking\\u2026';"
    "pollClickTs=Date.now();"
    "fetch('/api/poll',{method:'POST'}).then(function(r){return r.json();}).then(function(d){"
    "if(!d.queued){document.getElementById('pollmsg').textContent=d.reason;btn.disabled=false;btn.textContent='Check zones and areas now';pollClickTs=0;}"
    "else{document.getElementById('pollmsg').textContent='';}"
    "}).catch(function(){btn.disabled=false;btn.textContent='Check zones and areas now';pollClickTs=0;});"
    "}"
    "poll();"
    "</script>";

static esp_err_t status_page_get_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    send_raw_chunk(req, s_page_head, strlen(s_page_head));
    send_raw_chunk(req, NAV, sizeof(NAV) - 1);
    send_raw_chunk(req, STATUS_BODY, sizeof(STATUS_BODY) - 1);
    send_raw_chunk(req, PAGE_TAIL, sizeof(PAGE_TAIL) - 1);
    send_raw_chunk(req, NULL, 0);
    return ESP_OK;
}

/* GET /api/state -- the design's JSON shape, chunked (the zone array is
 * the one genuinely unbounded thing this firmware serves, up to
 * ATS_MODEL_MAX_ZONES=128). No raw status byte, no area_mask, no numeric
 * event code anywhere in this response --
 * `type` is the one exception the design notes itself carves out ("stays on the
 * authenticated diagnostics page"), and even that is a plain number here
 * because no confirmed zone-type name table exists yet (web_api.h's own
 * note on ats_web_zone_row_t.type). */
static esp_err_t api_state_get_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    ats_config_t *cfg = ats_web_server_config();
    ats_web_state_snapshot_t snap;
    get_state_snapshot(&snap);

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    send_chunk(req,
        "{\"link\":{\"state\":\"%s\",\"state_text\":\"%s\",\"in_state_s\":%lld,"
        "\"reconnects\":%u,\"last_rx_s\":%lld,\"backoff_s\":%lld,"
        "\"addr\":%u,\"addr_auto\":%s,\"fw\":\"%s\",\"poll_zone_s\":%u,",
        snap.state_name, snap.state_text, (long long)snap.in_state_s, snap.reconnects,
        (long long)snap.last_rx_s, (long long)snap.backoff_s, (unsigned)snap.addr,
        snap.addr_auto ? "true" : "false", snap.fw, (unsigned)cfg->poll_zone_s);
    {
        /* Panel-link error counters (link/ats_uart.h), inside the existing
         * `link` object because they are a property of the same connection.
         * Counts only -- no payload byte, so unconditional,
         * unlike `type` above which the design notes carves out specially. The page
         * renders them only when non-zero, so a healthy device shows nothing
         * new and a marginal line becomes visible without anyone reflashing
         * a diagnostics build. */
        ats_uart_link_stats_t ls;
        ats_uart_get_link_stats(&ls);
        send_chunk(req,
            "\"errors\":{\"frame\":%u,\"parity\":%u,\"breaks\":%u,\"overflow\":%u,"
            "\"buffer_full\":%u,\"crc\":%u,\"queue_drops\":%u}},",
            (unsigned)ls.frame_errors, (unsigned)ls.parity_errors, (unsigned)ls.breaks,
            (unsigned)ls.fifo_overflows, (unsigned)ls.buffer_full, (unsigned)ls.crc_errors,
            (unsigned)ls.rx_queue_drops);
    }
    {
        char ssid_esc[80];
        ats_json_escape(snap.ssid, ssid_esc, sizeof(ssid_esc));
        const char *iface_str = snap.iface == ATS_NET_IFACE_ETHERNET ? "ethernet"
                                 : snap.iface == ATS_NET_IFACE_WIFI   ? "wifi"
                                                                       : "none";
        /* ssid/rssi stay present but empty/0 on Ethernet -- consistent with
         * every other net_manager.h accessor's "never an error, best-effort"
         * convention -- rather than being omitted, so a script reading this
         * doesn't need two different shapes. */
        send_chunk(req, "\"net\":{\"iface\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":%d,\"hostname\":\"%s\",",
                   iface_str, ssid_esc, snap.ip, (int)snap.rssi, snap.hostname);
        /* Per-interface addressing, nested so the flat fields above keep
         * their existing meaning ("the active interface") for anything
         * already reading them. Always both keys, `present` false where the
         * interface doesn't exist -- same "one shape, never two" reason the
         * comment above gives for keeping ssid/rssi on an Ethernet device. */
        send_chunk(req,
            "\"eth\":{\"present\":%s,\"up\":%s,\"ip\":\"%s\",\"gw\":\"%s\"},"
            "\"wifi\":{\"present\":%s,\"up\":%s,\"ip\":\"%s\",\"gw\":\"%s\"}},",
            snap.eth_if.present ? "true" : "false", snap.eth_if.up ? "true" : "false",
            snap.eth_if.ip, snap.eth_if.gw,
            snap.wifi_if.present ? "true" : "false", snap.wifi_if.up ? "true" : "false",
            snap.wifi_if.ip, snap.wifi_if.gw);
    }
    {
        char host_esc[160];
        ats_json_escape(snap.mqtt_host, host_esc, sizeof(host_esc));
        send_chunk(req, "\"mqtt\":{\"connected\":%s,\"host\":\"%s\",\"base\":\"%s\"},",
                   snap.mqtt_connected ? "true" : "false", host_esc, snap.mqtt_base);
    }
    send_chunk(req,
        "\"dev\":{\"uptime_s\":%lld,\"version\":\"%s\",\"heap\":%u,\"heap_min\":%u,"
        "\"clock_skew_s\":%d,\"clock_synced_s\":%lld},",
        (long long)snap.uptime_s, snap.fw_version, (unsigned)snap.heap, (unsigned)snap.heap_min,
        (int)snap.skew_s, (long long)snap.skew_synced_s);

    send_chunk(req, "\"areas\":[");
    bool first = true;
    for (unsigned i = 0;; i++) {
        ats_web_area_row_t row;
        if (s_state.area_at == NULL || !s_state.area_at(s_state.ctx, i, &row)) {
            break;
        }
        char name_esc[80];
        ats_json_escape(row.name, name_esc, sizeof(name_esc));
        send_chunk(req,
            "%s{\"n\":%u,\"name\":\"%s\",\"armed\":%s,\"alarm\":%s,\"exit_time\":%s,\"entry_time\":%s,\"age_s\":%lld}",
            first ? "" : ",", row.number, name_esc, row.armed ? "true" : "false", row.alarm ? "true" : "false",
            row.exit_time ? "true" : "false", row.entry_time ? "true" : "false", (long long)row.age_s);
        first = false;
    }

    send_chunk(req, "],\"zones\":[");
    first = true;
    for (unsigned i = 0;; i++) {
        ats_web_zone_row_t row;
        if (s_state.zone_at == NULL || !s_state.zone_at(s_state.ctx, i, &row)) {
            break;
        }
        char name_esc[80];
        ats_json_escape(row.name, name_esc, sizeof(name_esc));
        bool stale = ats_web_is_stale(row.age_s, ATS_ZONE_STALE_AFTER_S);
        /* One socket write per zone rather than one for the row, one for
         * every area number and one for the suffix. Besides being cheaper,
         * this shortens the window in which a browser navigation can cut a
         * long /api/state response between tiny chunks. Sixteen one/two-
         * digit area numbers need at most 38 bytes including commas. */
        char areas[48] = "";
        for (int a = 1; a <= 16; a++) {
            if (row.area_mask & (1u << (a - 1))) {
                char area[5];
                snprintf(area, sizeof(area), "%s%d", areas[0] ? "," : "", a);
                strlcat(areas, area, sizeof(areas));
            }
        }
        send_chunk(req,
            "%s{\"n\":%u,\"name\":\"%s\",\"state\":\"%s\",\"alarm\":%s,\"bypassed\":%s,\"tamper\":%s,"
            "\"reports\":%s,\"source\":\"%s\",\"age_s\":%lld,\"areas\":[%s],\"type\":%u}",
            first ? "" : ",", row.number, name_esc, stale ? "unknown" : (row.open ? "open" : "closed"),
            row.alarm ? "true" : "false", row.bypassed ? "true" : "false", row.tamper ? "true" : "false",
            row.reports_changes ? "true" : "false",
            ats_web_classify_source(row.source, cfg->poll_zone_s > 0), (long long)row.age_s, areas,
            (unsigned)row.type);
        first = false;
    }
    send_chunk(req, "]");

    if (snap.last_event_known) {
        char name_esc[40];
        ats_json_escape(snap.last_event_name, name_esc, sizeof(name_esc));
        send_chunk(req, ",\"last_event\":{\"name\":\"%s\",\"area\":%d,\"zone\":%d,\"user\":%d,\"ts\":\"%s\"}",
                   name_esc, snap.last_event_area, snap.last_event_zone, snap.last_event_user, snap.last_event_ts);
    }
    send_chunk(req, "}");
    send_raw_chunk(req, NULL, 0);
    return ESP_OK;
}

/* POST /api/poll -- the design's "Poll now" button. Sets a coalescing flag the
 * HTTP task never blocks on; the panel task consumes it and calls
 * ats_panel_session_poll_now() on its own next loop pass. Guards checked in
 * the order the design's table lists them. */
static esp_err_t api_poll_post_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    ats_config_t *cfg = ats_web_server_config();
    const char *reason = NULL;
    if (cfg->passthrough_enabled) {
        reason = "passthrough";
    } else {
        ats_web_state_snapshot_t snap;
        get_state_snapshot(&snap);
        if (!snap.ready) {
            reason = "not_ready";
        } else if (web_now_ms() - s_last_poll_click_ms < ATS_POLL_NOW_RATE_LIMIT_MS) {
            reason = "rate_limited";
        }
        /* TODO(16c): once the poll quiet window lands, check it here and,
         * if active, hold the request (reason "deferred") instead of
         * dropping it -- the design's last guard row. Unreachable today: no
         * quiet window exists yet. */
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    if (reason != NULL) {
        send_chunk(req, "{\"queued\":false,\"reason\":\"%s\"}", reason);
    } else {
        s_last_poll_click_ms = web_now_ms();
        if (s_state.request_poll) {
            s_state.request_poll(s_state.ctx);
        }
        send_chunk(req, "{\"queued\":true}");
    }
    send_raw_chunk(req, NULL, 0);
    return ESP_OK;
}

/* POST /api/clear-latch -- build plan D9's "Clear latched alarms" button.
 * Sets a coalescing flag the HTTP task never blocks on; panel_task consumes
 * it, clears every zone's alarm latch under the model mutex, and marks a
 * full-state republish (main.c). Never touches the panel link, and needs no
 * `ready`/passthrough/rate-limit guard the way /api/poll does -- there is
 * nothing to ask the panel here, the latch is entirely local state, and
 * clearing it is safe in any session state. */
static esp_err_t api_clear_latch_post_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    if (s_state.request_clear_latch) {
        s_state.request_clear_latch(s_state.ctx);
        send_chunk(req, "{\"queued\":true}");
    } else {
        send_chunk(req, "{\"queued\":false,\"reason\":\"unavailable\"}");
    }
    send_raw_chunk(req, NULL, 0);
    return ESP_OK;
}

/* Status page's per-area "Simulate alarm" test button. Never touches the
 * panel: this only asks panel_task (through the state provider's
 * request_test_alarm callback) to publish a REAL zone-in-alarm event (a real
 * zone belonging to this area is picked there, main.c's
 * publish_test_alarm_event()) through the exact same /event + /alarm +
 * notify pipeline a genuine intrusion would use, so an installer can verify
 * MQTT/HA/notification wiring end to end without tripping a real detector.
 * The browser-side confirm() dialog is the only "are you sure" -- there is
 * no server-side confirmation step, the same trust boundary as every other
 * authenticated action on this page (e.g. Reboot). area_at()'s/zone_at()'s
 * own row-copy contract (web_api.h) makes both existence checks mutex-safe
 * without this module needing to know anything about how the model is
 * locked. The zone_at() scan is what catches an area with no zones at all
 * here, at the HTTP layer with a named reason -- instead of the request
 * being silently queued and doing nothing once panel_task finds no zone to
 * pick (main.c logs that case, but this button's caller never sees the log). */
static esp_err_t api_test_alarm_post_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    char body[32];
    read_body(req, body, sizeof(body)); /* tolerate empty/short body -- reported as bad_area below */
    char field[8];
    form_get(body, "area", field, sizeof(field));
    int area = field[0] ? atoi(field) : -1;

    const char *reason = NULL;
    if (area < 1 || area > 16) {
        reason = "bad_area";
    } else {
        bool found = false;
        for (unsigned i = 0; s_state.area_at != NULL; i++) {
            ats_web_area_row_t row;
            if (!s_state.area_at(s_state.ctx, i, &row)) {
                break;
            }
            if (row.number == (uint8_t)area) {
                found = true;
                break;
            }
        }
        bool has_zone = false;
        for (unsigned i = 0; found && s_state.zone_at != NULL; i++) {
            ats_web_zone_row_t row;
            if (!s_state.zone_at(s_state.ctx, i, &row)) {
                break;
            }
            if (row.area_mask & (1u << (area - 1))) {
                has_zone = true;
                break;
            }
        }
        if (!found) {
            reason = "unknown_area";
        } else if (!has_zone) {
            reason = "no_zones";
        } else if (s_state.request_test_alarm == NULL || !s_state.request_test_alarm(s_state.ctx, (uint8_t)area)) {
            reason = "queue_full";
        }
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    if (reason != NULL) {
        send_chunk(req, "{\"queued\":false,\"reason\":\"%s\"}", reason);
    } else {
        send_chunk(req, "{\"queued\":true}");
    }
    send_raw_chunk(req, NULL, 0);
    return ESP_OK;
}

/* Reboot is its own <form> on the home page now, not a second
 * submit button riding the settings form's formaction 
 * (that button used to silently discard whatever was unsaved). The body is
 * empty by construction; read_body()'s drain-and-ignore below is just
 * defensive against a non-empty request. */
static esp_err_t reboot_post_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    char discard[1536];
    read_body(req, discard, sizeof(discard));

    /* Countdown + auto-redirect to "/" -- safe here specifically because a
     * plain reboot doesn't change the device's network config (unlike
     * send_provisioning_result_page(), which deliberately does NOT get
     * this: that reboot joins a new WiFi network, so "/" on that page
     * means the SoftAP address that's about to stop existing). 20s covers
     * this firmware's own boot-to-web-server time with margin -- the web
     * server starts early in app_main(), well before the panel/WiFi/MQTT
     * settle, so it's normally reachable again well under that. */
    char buf[1536];
    int n = snprintf(buf, sizeof(buf),
        "%s<p class=\"ok\">Rebooting.</p><p>The device is restarting now.</p>"
        "<p>Returning to <a href=\"/\">the dashboard</a> in <span id=\"c\">20</span>s&hellip;</p>"
        "<script>"
        "var n=20,el=document.getElementById('c');"
        "var t=setInterval(function(){n--;if(el){el.textContent=n;}if(n<=0){clearInterval(t);location.href='/';}},1000);"
        "</script>"
        "%s",
        s_page_head, PAGE_TAIL);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, buf, n > 0 && (size_t)n < sizeof(buf) ? n : HTTPD_RESP_USE_STRLEN);

    xTaskCreate(reboot_task, "reboot", 2048, NULL, 2, NULL);
    return ESP_OK;
}

/* POST /wifi-forget -- clears the stored WiFi network and reboots.
 *
 * The point of this existing at all: the device lives inside the alarm panel
 * enclosure. Before this, the only way to move it to a different network was
 * the 10-second factory reset button, which means opening the enclosure --
 * tripping a tamper alarm on an armed system -- and wipes panel settings,
 * MQTT, notification rules and the web password along with the WiFi. This
 * clears two fields and keeps everything else.
 *
 * What happens next is worth knowing before reading the code: with an empty
 * SSID, ats_net_start() goes straight to AP-only (net_manager.c), and
 * is_provisioned() keys on the web password rather than on the SSID -- so the
 * device comes back up serving the NORMAL authenticated UI over its own AP,
 * not the first-time setup page. There is no separate "wifi-only portal" mode
 * to build; the page the installer needs is the one they already know, behind
 * the password they already have. */
static esp_err_t wifi_forget_post_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    char body[512];
    if (!read_body(req, body, sizeof(body))) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_send(req, "Request too large or malformed.", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    char confirm[8];
    form_get(body, "confirm", confirm, sizeof(confirm));
    if (confirm[0] == '\0') {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_send(req, "Not confirmed -- nothing was changed.", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    ats_config_t *cfg = ats_web_server_config();
    cfg->wifi_ssid[0] = '\0';
    cfg->wifi_pass[0] = '\0';
    cfg->wifi_recheck = false; /* nothing to re-check: it goes straight to AP */
    if (!ats_config_save(cfg)) {
        ESP_LOGE(TAG, "ats_config_save failed clearing WiFi");
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_send(req, "Could not save -- nothing was changed. See the device log.",
                        HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    char ap_ssid[24];
    ats_net_get_ap_ssid(ap_ssid, sizeof(ap_ssid));
    char ap_esc[48];
    html_escape(ap_ssid, ap_esc, sizeof(ap_esc));

    /* No auto-redirect countdown, for exactly the reason
     * send_provisioning_result_page() has none: this reboot takes the device
     * off the network this page arrived over, so "/" would point at an
     * address that is about to stop existing. */
    char buf[1400];
    int n = snprintf(buf, sizeof(buf),
        "%s<p class=\"ok\">WiFi cleared.</p>"
        "<p>The device is restarting and will leave this network. It comes back "
        "as its own WiFi access point, <b>%s</b>.</p>"
        "<p>Connect to that network, open <a href=\"http://192.168.4.1/\">"
        "http://192.168.4.1/</a>, sign in with the same web password, and set "
        "the new network under Settings &rarr; WiFi.</p>"
        "<p>Panel settings, MQTT, notification rules and your password have all "
        "been kept.</p>%s",
        s_page_head, ap_esc, PAGE_TAIL);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, buf, n > 0 && (size_t)n < sizeof(buf) ? n : HTTPD_RESP_USE_STRLEN);

    xTaskCreate(reboot_task, "reboot", 2048, NULL, 2, NULL);
    return ESP_OK;
}

static esp_err_t firmware_get_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }
    return send_firmware_page(req);
}

/* Streams the raw request body straight into ats_ota_upload_write() --
 * never buffers the whole (1+ MB) image. No multipart parsing: the
 * request body IS the image, byte for byte (send_firmware_page()'s own
 * fetch() call sends the File object directly as the body, no wrapper).
 * Real validation (checksum, signature) happens inside
 * ats_ota_upload_finish() -> esp_ota_end() -- this handler's own job is
 * just plumbing bytes through and turning the result into an HTTP
 * response. */
static esp_err_t api_ota_post_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    if (req->content_len == 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_send(req, "Empty upload.", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    char chunk[4096];
    size_t received = 0;
    bool in_progress = false;
    const char *err_msg = NULL;

    while (received < req->content_len) {
        size_t want = req->content_len - received;
        if (want > sizeof(chunk)) {
            want = sizeof(chunk);
        }
        int r = httpd_req_recv(req, chunk, want);
        if (r <= 0) {
            err_msg = "Connection lost during upload.";
            break;
        }

        if (!in_progress) {
            /* Cheap rejection of an obviously wrong file before touching
             * flash. The real validation happens at finish(). */
            if (ats_ota_looks_like_encrypted_image((const uint8_t *)chunk, (size_t)r)) {
                err_msg = "This is an encrypted firmware image, which this firmware does not support. "
                          "Upload the plain signed .bin.";
                break;
            }
            if (!ats_ota_looks_like_esp_image((const uint8_t *)chunk, (size_t)r)) {
                err_msg = "Doesn't look like a firmware image at all.";
                break;
            }
            if (!ats_ota_upload_begin()) {
                err_msg = "Could not start the update -- see the device log.";
                break;
            }
            in_progress = true;
        }

        if (!ats_ota_upload_write(chunk, (size_t)r)) {
            in_progress = false; /* upload_write() already aborted */
            err_msg = "Write failed -- see the device log.";
            break;
        }
        received += (size_t)r;
    }

    if (err_msg == NULL && in_progress) {
        if (!ats_ota_upload_finish()) {
            err_msg = "Image rejected -- wrong signature or a corrupt file.";
        }
        in_progress = false; /* finish() always ends the upload, success or not */
    } else if (in_progress) {
        ats_ota_upload_abort();
    }

    if (err_msg != NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_send(req, err_msg, HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
    xTaskCreate(reboot_task, "reboot", 2048, NULL, 2, NULL);
    return ESP_OK;
}

/* ---- notifications page ---- */

static const char *const NOTIFY_CLASS_NAMES[] = {
    "alarm", "tamper", "arm", "disarm", "trouble", "access", "system", "all",
};
static const uint8_t NOTIFY_CLASS_BITS[] = {
    ATS_NOTIFY_CLASS_ALARM,   ATS_NOTIFY_CLASS_TAMPER, ATS_NOTIFY_CLASS_ARM,    ATS_NOTIFY_CLASS_DISARM,
    ATS_NOTIFY_CLASS_TROUBLE, ATS_NOTIFY_CLASS_ACCESS, ATS_NOTIFY_CLASS_SYSTEM, ATS_NOTIFY_CLASS_ALL,
};
#define NOTIFY_CLASS_COUNT (sizeof(NOTIFY_CLASS_NAMES) / sizeof(NOTIFY_CLASS_NAMES[0]))

static ats_notify_auth_type_t auth_type_from_str(const char *s)
{
    if (strcmp(s, "bearer") == 0) return ATS_NOTIFY_AUTH_BEARER;
    if (strcmp(s, "basic") == 0) return ATS_NOTIFY_AUTH_BASIC;
    if (strcmp(s, "header") == 0) return ATS_NOTIFY_AUTH_HEADER;
    return ATS_NOTIFY_AUTH_NONE;
}

static ats_notify_body_type_t body_type_from_str(const char *s)
{
    if (strcmp(s, "form") == 0) return ATS_NOTIFY_BODY_FORM;
    return ATS_NOTIFY_BODY_JSON;
}

static const char DEFAULT_BODY_TEMPLATE[] =
    "{&quot;device&quot;:&quot;{{device_id}}&quot;,&quot;ts&quot;:&quot;{{ts}}&quot;,"
    "&quot;event&quot;:&quot;{{event_name}}&quot;}";

/* Shared by notify_get_handler for both the blank "Add rule" form
 * (`rule` == NULL) and the pre-filled "Edit rule" form reached via a rule's
 * "Edit" link (`rule` != NULL, `edit_idx` its index). auth_token/auth_pass
 * are deliberately never pre-filled either way -- notify_update_post_handler
 * treats a blank submission as "keep the current secret", the same
 * blank-means-keep convention the dashboard's own panel/MQTT passwords use
 * (the design's "never returned by the config API" spirit, applied here
 * even though these aren't technically covered by that section). The body
 * textarea's content is sent as its own raw chunk rather than through
 * send_chunk()'s small buffer -- an escaped 511-char template can expand to
 * ~3 KB (every '"' becomes 6-byte &quot;), too big to route through a
 * shared small-buffer helper without enlarging it for every other caller
 * too. */
static esp_err_t send_rule_form(httpd_req_t *req, const ats_notify_rule_t *rule, int edit_idx)
{
    bool editing = (rule != NULL);
    char name_esc[80] = "", url_esc[260] = "", auth_user_esc[300] = "", auth_header_esc[64] = "";
    char areas_buf[64] = "";
    static char body_esc[3100]; /* static: see notify_add_post_handler's stack-sizing comment -- same reasoning */

    if (editing) {
        html_escape(rule->name, name_esc, sizeof(name_esc));
        html_escape(rule->url, url_esc, sizeof(url_esc));
        html_escape(rule->auth_user, auth_user_esc, sizeof(auth_user_esc));
        html_escape(rule->auth_header_name, auth_header_esc, sizeof(auth_header_esc));
        html_escape(rule->body, body_esc, sizeof(body_esc));
        for (int i = 0; i < ATS_NOTIFY_MAX_MATCH_AREAS; i++) {
            if (rule->match_areas[i] != 0) {
                char n[8];
                snprintf(n, sizeof(n), "%s%u", areas_buf[0] ? "," : "", (unsigned)rule->match_areas[i]);
                strlcat(areas_buf, n, sizeof(areas_buf));
            }
        }
    }

    send_chunk(req, "<fieldset><legend>%s</legend><form method=\"POST\" action=\"%s\">",
               editing ? "Edit rule" : "Add rule", editing ? "/notify/update" : "/notify/add");
    if (editing) {
        send_chunk(req, "<input type=\"hidden\" name=\"idx\" value=\"%d\">", edit_idx);
    }
    send_chunk(req, "<label>Name<input name=\"name\" value=\"%s\" maxlength=\"31\" required></label>", name_esc);
    send_chunk(req, "<label><input type=\"checkbox\" name=\"enabled\" style=\"width:auto\"%s> Enabled</label>",
               (editing && rule->enabled) ? " checked" : "");
    send_chunk(req, "<label>Classes (any match fires the rule)</label>");
    for (unsigned c = 0; c < NOTIFY_CLASS_COUNT; c++) {
        bool checked = editing && (rule->match_classes & NOTIFY_CLASS_BITS[c]);
        send_chunk(req,
            "<label style=\"display:inline-block;width:auto;margin-right:1em\">"
            "<input type=\"checkbox\" name=\"class_%s\" style=\"width:auto\"%s> %s</label>",
            NOTIFY_CLASS_NAMES[c], checked ? " checked" : "", NOTIFY_CLASS_NAMES[c]);
    }
    send_chunk(req, "<label>Areas (comma-separated, blank = all)<input name=\"areas\" value=\"%s\" placeholder=\"1,2\"></label>",
               areas_buf);
    send_chunk(req, "<label><input type=\"checkbox\" name=\"live_only\" style=\"width:auto\"%s> Live events only</label>",
               (!editing || rule->live_only) ? " checked" : "");
    send_chunk(req, "<label>URL ({{vars}} substituted, URL-encoded)<input name=\"url\" type=\"url\" value=\"%s\" maxlength=\"127\" required></label>", url_esc);
    send_chunk(req, "<label>Method<select name=\"method\"><option%s>POST</option><option%s>GET</option></select></label>",
               (!editing || strcmp(rule->method, "POST") == 0) ? " selected" : "",
               (editing && strcmp(rule->method, "GET") == 0) ? " selected" : "");
    {
        ats_notify_body_type_t bt = editing ? rule->body_type : ATS_NOTIFY_BODY_JSON;
        send_chunk(req,
            "<label>Content type<select name=\"body_type\">"
            "<option value=\"json\"%s>JSON</option>"
            "<option value=\"form\"%s>Form (application/x-www-form-urlencoded)</option>"
            "</select></label>",
            bt == ATS_NOTIFY_BODY_JSON ? " selected" : "", bt == ATS_NOTIFY_BODY_FORM ? " selected" : "");
    }
    {
        ats_notify_auth_type_t at = editing ? rule->auth_type : ATS_NOTIFY_AUTH_NONE;
        send_chunk(req,
            "<label>Auth<select name=\"auth_type\">"
            "<option value=\"none\"%s>None</option><option value=\"bearer\"%s>Bearer token</option>"
            "<option value=\"basic\"%s>Basic (user/pass)</option><option value=\"header\"%s>Custom header</option>"
            "</select></label>",
            at == ATS_NOTIFY_AUTH_NONE ? " selected" : "", at == ATS_NOTIFY_AUTH_BEARER ? " selected" : "",
            at == ATS_NOTIFY_AUTH_BASIC ? " selected" : "", at == ATS_NOTIFY_AUTH_HEADER ? " selected" : "");
    }
    send_chunk(req, "<label>Token / header value%s<input name=\"auth_token\" maxlength=\"63\"></label>",
               editing ? " (blank = keep current)" : "");
    send_chunk(req, "<label>Username (basic auth, up to 47 characters)<input name=\"auth_user\" value=\"%s\" maxlength=\"47\"></label>", auth_user_esc);
    send_chunk(req, "<label>Password (basic auth, up to 47 characters)%s<input name=\"auth_pass\" type=\"password\" maxlength=\"47\"></label>",
               editing ? " (blank = keep current)" : "");
    send_chunk(req, "<label>Header name (custom auth)<input name=\"auth_header_name\" value=\"%s\" maxlength=\"31\" placeholder=\"X-API-Key\"></label>",
               auth_header_esc);
    send_chunk(req,
        "<label>Body template ({{vars}} substituted -- device_id, ts, event_name, event_class, "
        "area/area_name, zone/zone_name, user/user_name, panel_firmware -- escaped for JSON or "
        "URL-encoded for Form, per Content type above)"
        "<textarea name=\"body\" rows=\"4\" maxlength=\"511\">");
    {
        const char *body_content = editing ? body_esc : DEFAULT_BODY_TEMPLATE;
        send_raw_chunk(req, body_content, strlen(body_content));
    }
    send_chunk(req, "</textarea></label>");
    send_chunk(req, "<label>Retry count<input name=\"retry_count\" value=\"%u\"></label>",
               editing ? (unsigned)rule->retry_count : 3u);
    send_chunk(req, "<label>Retry backoff, ms<input name=\"retry_backoff_ms\" value=\"%u\"></label>",
               editing ? (unsigned)rule->retry_backoff_ms : 2000u);
    send_chunk(req, "<button type=\"submit\">%s</button>%s</form></fieldset>", editing ? "Save changes" : "Add rule",
               editing ? " <a href=\"/notify\">Cancel</a>" : "");
    return ESP_OK;
}

static esp_err_t notify_get_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    send_raw_chunk(req, s_page_head, strlen(s_page_head));
    send_raw_chunk(req, NAV, sizeof(NAV) - 1);
    send_chunk(req, "<h2>Notifications</h2>");

    uint32_t fail = ats_notify_http_failure_count();
    uint32_t overflow = ats_notify_http_overflow_count();
    if (fail > 0) {
        char err_esc[150];
        html_escape(ats_notify_http_last_error(), err_esc, sizeof(err_esc));
        send_chunk(req, "<p class=\"err\">%u delivery failure(s) since boot. Last: %s</p>", (unsigned)fail, err_esc);
    }
    if (overflow > 0) {
        send_chunk(req, "<p class=\"err\">%u notification(s) dropped, queue overflow.</p>", (unsigned)overflow);
    }

    uint8_t count;
    const ats_notify_rule_t *rules = ats_notify_rules_get_all(&count);

    /* "?edit=N" from the per-rule Edit link below -- pre-fills the Add-rule
     * form (renamed "Edit rule" for this request) with rule N's current
     * values instead of leaving it blank. */
    int edit_idx = -1;
    char query[64];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char field[8];
        form_get(query, "edit", field, sizeof(field));
        if (field[0] != '\0') {
            int idx = atoi(field);
            if (idx >= 0 && idx < count) {
                edit_idx = idx;
            }
        }
    }

    send_chunk(req, "<fieldset><legend>Rules (%u/%u)</legend>", (unsigned)count, ATS_NOTIFY_MAX_RULES);
    if (count == 0) {
        send_chunk(req, "<p>No rules configured.</p>");
    }
    for (uint8_t i = 0; i < count; i++) {
        const ats_notify_rule_t *r = &rules[i];
        /* Name and classes only -- deliberately NOT the URL/method/body
         * type here. Those three used to share this send_chunk() call
         * (url_esc alone was a 260-byte buffer), and a long configured URL
         * pushed the fully-substituted row past send_chunk()'s fixed
         * 700-byte buffer, silently truncating whatever came after --
         * exactly the class of bug the settings-page save buttons hit.
         * The URL is still fully visible on the pre-filled Edit form; this
         * summary line only needs to say what the rule is and what it
         * matches, not where it posts to. */
        char name_esc[80];
        html_escape(r->name, name_esc, sizeof(name_esc));

        char classes[96];
        classes[0] = '\0';
        for (unsigned c = 0; c < NOTIFY_CLASS_COUNT; c++) {
            if (r->match_classes & NOTIFY_CLASS_BITS[c]) {
                strlcat(classes, NOTIFY_CLASS_NAMES[c], sizeof(classes));
                strlcat(classes, " ", sizeof(classes));
            }
        }

        send_chunk(req, "<p><b>%s</b> -- %s<br><small>classes: %s| %s</small><br>", name_esc,
            r->enabled ? "enabled" : "disabled", classes, r->live_only ? "live only" : "live + backlog");
        send_chunk(req,
            "<a href=\"/notify?edit=%u\">Edit</a> "
            "<form style=\"display:inline\" method=\"POST\" action=\"/notify/toggle\">"
            "<input type=\"hidden\" name=\"idx\" value=\"%u\"><button type=\"submit\">%s</button></form> "
            "<form style=\"display:inline\" method=\"POST\" action=\"/notify/test\">"
            "<input type=\"hidden\" name=\"idx\" value=\"%u\"><button type=\"submit\">Test</button></form> "
            "<form style=\"display:inline\" method=\"POST\" action=\"/notify/delete\">"
            "<input type=\"hidden\" name=\"idx\" value=\"%u\"><button type=\"submit\">Delete</button></form></p>",
            (unsigned)i, (unsigned)i, r->enabled ? "Disable" : "Enable", (unsigned)i, (unsigned)i);
    }
    send_chunk(req, "</fieldset>");

    if (send_rule_form(req, edit_idx >= 0 ? &rules[edit_idx] : NULL, edit_idx) != ESP_OK) {
        return ESP_FAIL;
    }

    send_chunk(req, "%s", PAGE_TAIL);
    send_raw_chunk(req, NULL, 0);
    return ESP_OK;
}

/* Shared by add/update. `rule` must already hold the starting point --
 * ats_notify_rule_defaults() for Add, the existing rule for Update -- since
 * `keep_blank_secrets` only skips overwriting auth_token/auth_pass when the
 * submitted field is empty, it doesn't invent a value to fall back to.
 * `field`/`field_cap` is the caller's scratch buffer (sized once by the
 * caller rather than once per field here). */
static void parse_rule_form(const char *body_form, char *field, size_t field_cap, ats_notify_rule_t *rule,
                             bool keep_blank_secrets)
{
    form_get(body_form, "name", field, field_cap);
    strlcpy(rule->name, field, sizeof(rule->name));

    form_get(body_form, "enabled", field, field_cap);
    rule->enabled = (strcmp(field, "on") == 0);

    rule->match_classes = 0;
    for (unsigned c = 0; c < NOTIFY_CLASS_COUNT; c++) {
        char key[16];
        snprintf(key, sizeof(key), "class_%s", NOTIFY_CLASS_NAMES[c]);
        form_get(body_form, key, field, field_cap);
        if (strcmp(field, "on") == 0) {
            rule->match_classes |= NOTIFY_CLASS_BITS[c];
        }
    }

    memset(rule->match_areas, 0, sizeof(rule->match_areas));
    form_get(body_form, "areas", field, field_cap);
    {
        int idx = 0;
        char *save = NULL;
        char *tok = strtok_r(field, ",", &save);
        while (tok && idx < ATS_NOTIFY_MAX_MATCH_AREAS) {
            int a = atoi(tok);
            if (a > 0 && a <= 255) {
                rule->match_areas[idx++] = (uint8_t)a;
            }
            tok = strtok_r(NULL, ",", &save);
        }
    }

    form_get(body_form, "live_only", field, field_cap);
    rule->live_only = (strcmp(field, "on") == 0);

    form_get(body_form, "url", field, field_cap);
    strlcpy(rule->url, field, sizeof(rule->url));
    form_get(body_form, "method", field, field_cap);
    strlcpy(rule->method, field[0] ? field : "POST", sizeof(rule->method));

    form_get(body_form, "body_type", field, field_cap);
    rule->body_type = body_type_from_str(field);

    form_get(body_form, "auth_type", field, field_cap);
    rule->auth_type = auth_type_from_str(field);

    form_get(body_form, "auth_token", field, field_cap);
    if (field[0] != '\0' || !keep_blank_secrets) {
        strlcpy(rule->auth_token, field, sizeof(rule->auth_token));
    }
    form_get(body_form, "auth_user", field, field_cap);
    strlcpy(rule->auth_user, field, sizeof(rule->auth_user));
    form_get(body_form, "auth_pass", field, field_cap);
    if (field[0] != '\0' || !keep_blank_secrets) {
        strlcpy(rule->auth_pass, field, sizeof(rule->auth_pass));
    }
    form_get(body_form, "auth_header_name", field, field_cap);
    strlcpy(rule->auth_header_name, field, sizeof(rule->auth_header_name));

    form_get(body_form, "body", field, field_cap);
    strlcpy(rule->body, field, sizeof(rule->body));

    form_get(body_form, "retry_count", field, field_cap);
    int rc = field[0] ? atoi(field) : 3;
    rule->retry_count = (uint8_t)(rc < 0 ? 0 : rc > 10 ? 10 : rc);

    form_get(body_form, "retry_backoff_ms", field, field_cap);
    int rb = field[0] ? atoi(field) : 2000;
    rule->retry_backoff_ms = (uint16_t)(rb < 100 ? 100 : rb > 60000 ? 60000 : rb);
}

static esp_err_t notify_add_post_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    uint8_t count;
    const ats_notify_rule_t *existing = ats_notify_rules_get_all(&count);
    if (count >= ATS_NOTIFY_MAX_RULES) {
        char buf[1100]; /* the head alone is ~500 B, plus up to two escaped device names */
        int n = snprintf(buf, sizeof(buf),
            "%s<p class=\"err\">Rule limit reached (%u). Delete one first.</p>"
            "<p><a href=\"/notify\">&larr; Back</a></p>%s",
            s_page_head, ATS_NOTIFY_MAX_RULES, PAGE_TAIL);
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        httpd_resp_send(req, buf, n > 0 && (size_t)n < sizeof(buf) ? n : HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    char body_form[3072];
    if (!read_body(req, body_form, sizeof(body_form))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "form body too large or malformed");
        return ESP_OK;
    }

    ats_notify_rule_t rule;
    ats_notify_rule_defaults(&rule); /* seeds match_codes to the "unused" sentinel and sane retry defaults */
    char field[600];
    parse_rule_form(body_form, field, sizeof(field), &rule, false); /* Add: a blank secret field is genuinely blank, nothing to "keep" */

    /* Not a stack local: each ats_notify_rule_t is ~900 bytes, so 8 of them
     * (on top of this handler's other buffers, several deep into form_get's
     * own calls) risks overrunning httpd's task stack. Shared, not a
     * per-handler static: that change reclaimed 28.8 KB of .bss by collapsing five
     * copies of this buffer into one -- see ats_notify_rules_scratch()'s
     * header comment for why that is safe here. */
    ats_notify_rule_t *all = ats_notify_rules_scratch();
    memcpy(all, existing, count * sizeof(ats_notify_rule_t));
    all[count] = rule;
    count++;
    ats_notify_rules_set_all(all, count);
    if (!ats_config_save_notify_rules(all, count)) {
        ESP_LOGE(TAG, "ats_config_save_notify_rules failed");
    }

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/notify");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t notify_update_post_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    uint8_t count;
    const ats_notify_rule_t *existing = ats_notify_rules_get_all(&count);

    char body_form[3072];
    if (!read_body(req, body_form, sizeof(body_form))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "form body too large or malformed");
        return ESP_OK;
    }

    char field[600];
    form_get(body_form, "idx", field, sizeof(field));
    int idx = field[0] ? atoi(field) : -1;
    if (idx < 0 || idx >= count) {
        httpd_resp_set_status(req, "303 See Other");
        httpd_resp_set_hdr(req, "Location", "/notify");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }

    ats_notify_rule_t rule = existing[idx]; /* start from the current rule, not defaults -- preserves auth_token/auth_pass unless overwritten below */
    parse_rule_form(body_form, field, sizeof(field), &rule, true); /* Update: blank auth_token/auth_pass keep the current secret */

    ats_notify_rule_t *all = ats_notify_rules_scratch(); /* shared: see notify_add_post_handler's comment */
    memcpy(all, existing, count * sizeof(ats_notify_rule_t));
    all[idx] = rule;
    ats_notify_rules_set_all(all, count);
    if (!ats_config_save_notify_rules(all, count)) {
        ESP_LOGE(TAG, "ats_config_save_notify_rules failed");
    }

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/notify");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

/* Shared by delete/toggle/test: reads the "idx" field out of a urlencoded
 * body. Returns -1 if missing, unparseable, or out of range for `count`. */
static int read_rule_idx(httpd_req_t *req, uint8_t count)
{
    char body_form[128];
    if (!read_body(req, body_form, sizeof(body_form))) {
        return -1;
    }
    char field[8];
    form_get(body_form, "idx", field, sizeof(field));
    if (field[0] == '\0') {
        return -1;
    }
    int idx = atoi(field);
    return (idx >= 0 && idx < count) ? idx : -1;
}

static void redirect_to_notify(httpd_req_t *req)
{
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/notify");
    httpd_resp_send(req, NULL, 0);
}

static esp_err_t notify_delete_post_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    uint8_t count;
    const ats_notify_rule_t *existing = ats_notify_rules_get_all(&count);
    int idx = read_rule_idx(req, count);
    if (idx < 0) {
        redirect_to_notify(req);
        return ESP_OK;
    }

    ats_notify_rule_t *all = ats_notify_rules_scratch(); /* shared: see notify_add_post_handler's comment */
    memcpy(all, existing, count * sizeof(ats_notify_rule_t));
    for (int i = idx; i < count - 1; i++) {
        all[i] = all[i + 1];
    }
    count--;
    ats_notify_rules_set_all(all, count);
    if (!ats_config_save_notify_rules(all, count)) {
        ESP_LOGE(TAG, "ats_config_save_notify_rules failed");
    }

    redirect_to_notify(req);
    return ESP_OK;
}

static esp_err_t notify_toggle_post_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    uint8_t count;
    const ats_notify_rule_t *existing = ats_notify_rules_get_all(&count);
    int idx = read_rule_idx(req, count);
    if (idx < 0) {
        redirect_to_notify(req);
        return ESP_OK;
    }

    ats_notify_rule_t *all = ats_notify_rules_scratch(); /* shared: see notify_add_post_handler's comment */
    memcpy(all, existing, count * sizeof(ats_notify_rule_t));
    all[idx].enabled = !all[idx].enabled;
    ats_notify_rules_set_all(all, count);
    if (!ats_config_save_notify_rules(all, count)) {
        ESP_LOGE(TAG, "ats_config_save_notify_rules failed");
    }

    redirect_to_notify(req);
    return ESP_OK;
}

/* "a Test button that sends a sample event". Uses the exact
 * example row from the design's own variable table as the canned sample, so
 * a successful test also doubles as a check that the documented variables
 * actually render the way the spec says they do. Bypasses match filtering
 * entirely (enabled/disabled, classes, areas, live_only) -- Test always
 * fires, that's the point of the button. */
static esp_err_t notify_test_post_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    uint8_t count;
    const ats_notify_rule_t *rules = ats_notify_rules_get_all(&count);
    int idx = read_rule_idx(req, count);
    if (idx < 0) {
        redirect_to_notify(req);
        return ESP_OK;
    }
    const ats_notify_rule_t *rule = &rules[idx];

    ats_notify_template_vars_t vars = {
        .device_id = s_status.device_id(s_status.ctx),
        .device_name = ats_web_server_config()->dev_name,
        .ts = "2026-08-12T13:45:58",
        .ts_epoch = "1786621558",
        .event_name = "area_armed", /* the product vocabulary, event_vocab.h */
        .event_class = "arm",
        .area = "2", .area_id = "area_2", .area_name = "Verdieping",
        .zone = "13", .zone_id = "zone_13", .zone_name = "BM Hall Entree",
        .user = "1", .user_id = "user_1", .user_name = "Test Person",
        .panel_firmware = s_status.fw_version(s_status.ctx),
    };

    ats_notify_delivery_t d;
    memset(&d, 0, sizeof(d));
    char test_label[48];
    snprintf(test_label, sizeof(test_label), "%s (test)", rule->name);
    strlcpy(d.rule_name, test_label, sizeof(d.rule_name)); /* strlcpy truncates silently -- fine, this is just a log/diagnostics label */
    ats_notify_template_render(rule->url, &vars, ATS_NOTIFY_ESCAPE_URL, d.url, sizeof(d.url));
    strlcpy(d.method, rule->method, sizeof(d.method));
    d.auth_type = rule->auth_type;
    strlcpy(d.auth_token, rule->auth_token, sizeof(d.auth_token));
    strlcpy(d.auth_user, rule->auth_user, sizeof(d.auth_user));
    strlcpy(d.auth_pass, rule->auth_pass, sizeof(d.auth_pass));
    strlcpy(d.auth_header_name, rule->auth_header_name, sizeof(d.auth_header_name));
    d.body_type = rule->body_type;
    ats_notify_template_render(rule->body, &vars,
        rule->body_type == ATS_NOTIFY_BODY_FORM ? ATS_NOTIFY_ESCAPE_URL : ATS_NOTIFY_ESCAPE_JSON,
        d.body, sizeof(d.body));
    d.retry_count = rule->retry_count;
    d.retry_backoff_ms = rule->retry_backoff_ms;
    ats_notify_http_enqueue(&d);

    char buf[900];
    char name_esc[80];
    html_escape(rule->name, name_esc, sizeof(name_esc));
    int n = snprintf(buf, sizeof(buf),
        "%s<p class=\"ok\">Test event queued for '%s'.</p>"
        "<p>Check the endpoint, or come back here -- a failure after retries "
        "shows up as a delivery failure above.</p><p><a href=\"/notify\">&larr; Back</a></p>%s",
        s_page_head, name_esc, PAGE_TAIL);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, buf, n > 0 && (size_t)n < sizeof(buf) ? n : HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* ---- live log viewer ---- */

typedef struct {
    httpd_req_t *req;
    bool         first;
    esp_err_t    error;
} log_json_ctx_t;

static void log_line_json_cb(const ats_log_line_t *line, void *ctx_)
{
    log_json_ctx_t *ctx = ctx_;
    if (ctx->error != ESP_OK) {
        return; /* ats_log_buffer_read() cannot break early; never touch the dead socket again */
    }
    /* Generous rather than exact -- worst case every byte of msg becomes a
     * 6-byte \u00XX escape (ats_json_escape's own control-char rule). */
    char esc_tag[ATS_LOG_TAG_MAX * 6];
    char esc_msg[ATS_LOG_LINE_MAX * 6];
    ats_json_escape(line->tag, esc_tag, sizeof(esc_tag));
    ats_json_escape(line->msg, esc_msg, sizeof(esc_msg));

    char chunk[sizeof(esc_msg) + sizeof(esc_tag) + 64];
    int n = snprintf(chunk, sizeof(chunk), "%s{\"seq\":%lu,\"t\":%lu,\"lvl\":\"%c\",\"tag\":\"%s\",\"msg\":\"%s\"}",
                      ctx->first ? "" : ",", (unsigned long)line->seq, (unsigned long)line->t_ms, line->level,
                      esc_tag, esc_msg);
    ctx->error = httpd_resp_send_chunk(ctx->req, chunk,
        n > 0 && (size_t)n < sizeof(chunk) ? n : HTTPD_RESP_USE_STRLEN);
    if (ctx->error == ESP_OK) {
        ctx->first = false;
    }
}

typedef struct {
    httpd_req_t *req;
    esp_err_t    error;
} log_text_ctx_t;

static void log_line_text_cb(const ats_log_line_t *line, void *ctx_)
{
    log_text_ctx_t *ctx = ctx_;
    if (ctx->error != ESP_OK) {
        return;
    }
    char chunk[ATS_LOG_LINE_MAX + 64];
    int n = snprintf(chunk, sizeof(chunk), "%lu %c %s: %s\n", (unsigned long)line->t_ms, line->level, line->tag,
                      line->msg);
    ctx->error = httpd_resp_send_chunk(ctx->req, chunk,
        n > 0 && (size_t)n < sizeof(chunk) ? n : HTTPD_RESP_USE_STRLEN);
}

/* GET /api/log?since=<seq> (JSON, capped at 32 lines/response)
 * or GET /api/log?format=text (the whole retained buffer, text/plain, for
 * copy-paste into a support ticket). Behind Basic auth either way:
 * "even a production-hardened log names zones, areas and users and
 * narrates arm/disarm activity". */
static esp_err_t api_log_get_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    char query[64] = "";
    httpd_req_get_url_query_str(req, query, sizeof(query)); /* ESP_ERR_NOT_FOUND with no query string -- query[] stays "" */

    char field[16];
    form_get(query, "format", field, sizeof(field));
    if (strcmp(field, "text") == 0) {
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        log_text_ctx_t ctx = { .req = req, .error = ESP_OK };
        ats_log_buffer_read(0, ATS_LOG_SLOTS, log_line_text_cb, &ctx);
        if (ctx.error != ESP_OK) {
            return ESP_FAIL;
        }
        send_raw_chunk(req, NULL, 0);
        return ESP_OK;
    }

    form_get(query, "since", field, sizeof(field));
    uint32_t since = field[0] ? (uint32_t)strtoul(field, NULL, 10) : 0;

    uint32_t head = ats_log_buffer_head();
    uint32_t oldest = ats_log_buffer_oldest();
    /* Lines that existed between `since` and `oldest` but were evicted
     * before this request arrived -- the same arithmetic the /logs page's
     * own client-side gap check uses, computed here too so a script hitting
     * this endpoint directly doesn't have to re-derive it. */
    uint32_t dropped = (since + 1 < oldest) ? (oldest - since - 1) : 0;

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    send_chunk(req, "{\"head\":%lu,\"oldest\":%lu,\"dropped\":%lu,\"lines\":[", (unsigned long)head,
               (unsigned long)oldest, (unsigned long)dropped);
    log_json_ctx_t ctx = { .req = req, .first = true, .error = ESP_OK };
    ats_log_buffer_read(since, 32, log_line_json_cb, &ctx);
    if (ctx.error != ESP_OK) {
        return ESP_FAIL;
    }
    send_chunk(req, "]}");
    send_raw_chunk(req, NULL, 0);
    return ESP_OK;
}

/* /logs: inline JS only (no CDN -- the device may have no
 * internet), polling /api/log every 1.5s rather than SSE/WebSocket 
 * (esp_http_server's single worker task means a streaming handler would
 * block every other route for the life of the connection). textContent,
 * never innerHTML, for anything derived from a log line -- log messages can
 * contain zone/area/user names and arbitrary panel text, none of it
 * trusted enough to parse as markup. */
static esp_err_t logs_get_handler(httpd_req_t *req)
{
    ats_web_auth_result_t auth = ats_web_check_auth(req);
    if (auth != ATS_WEB_AUTH_OK) {
        return ats_web_send_auth_error(req, auth);
    }

    static const char BODY[] =
        "<h2>Live log</h2>"
        "<p><label>Level <select id=\"lvl\">"
        "<option value=\"V\">All</option><option value=\"D\">Debug+</option>"
        "<option value=\"I\" selected>Info+</option><option value=\"W\">Warnings+</option>"
        "<option value=\"E\">Errors only</option></select></label> "
        "<button type=\"button\" id=\"pausebtn\" onclick=\"togglePause()\">Pause</button> "
        "<button type=\"button\" onclick=\"clearLog()\">Clear</button> "
        "<a href=\"/api/log?format=text\">Download as text</a></p>"
        "<pre id=\"log\" style=\"background:#111;color:#ddd;padding:0.8em;height:60vh;overflow:auto;"
        "font-size:0.8em;white-space:pre-wrap;word-break:break-all\"></pre>"
        "<script>"
        "var lastSeq=0,paused=false;"
        "var order={E:0,W:1,I:2,D:3,V:4};"
        "function atBottom(el){return el.scrollHeight-el.scrollTop-el.clientHeight<20;}"
        "function addLine(l){"
        "var el=document.getElementById('log');var stick=atBottom(el);"
        "var min=document.getElementById('lvl').value;"
        "var div=document.createElement('div');"
        "div.className='lvl-'+l.lvl;"
        "if(l.lvl in order && order[l.lvl]>order[min]){div.style.display='none';}"
        "div.textContent='['+l.t+'] '+l.lvl+' '+l.tag+': '+l.msg;"
        "el.appendChild(div);"
        "if(stick){el.scrollTop=el.scrollHeight;}"
        "}"
        "function addGap(n){"
        "var el=document.getElementById('log');var stick=atBottom(el);"
        "var div=document.createElement('div');div.style.color='#f80';"
        "div.textContent='-- '+n+' line(s) lost --';"
        "el.appendChild(div);"
        "if(stick){el.scrollTop=el.scrollHeight;}"
        "}"
        "function applyFilter(){"
        "var min=document.getElementById('lvl').value;"
        "var kids=document.getElementById('log').children;"
        "for(var i=0;i<kids.length;i++){"
        "var lvl=kids[i].className.replace('lvl-','');"
        "kids[i].style.display=(lvl in order && order[lvl]>order[min])?'none':'';"
        "}"
        "}"
        "document.getElementById('lvl').addEventListener('change',applyFilter);"
        "function togglePause(){paused=!paused;document.getElementById('pausebtn').textContent=paused?'Resume':'Pause';}"
        "function clearLog(){document.getElementById('log').innerHTML='';}"
        "function poll(){"
        "if(paused||document.hidden){setTimeout(poll,1500);return;}"
        "fetch('/api/log?since='+lastSeq).then(function(r){return r.json();}).then(function(d){"
        "if(d.dropped>0){addGap(d.dropped);}"
        "d.lines.forEach(function(l){addLine(l);lastSeq=l.seq;});"
        "}).catch(function(){}).then(function(){setTimeout(poll,1500);});"
        "}"
        "poll();"
        "</script>";

    char buf[3200];
    int n = snprintf(buf, sizeof(buf), "%s%s%s%s", s_page_head, NAV, BODY, PAGE_TAIL);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, buf, n > 0 && (size_t)n < sizeof(buf) ? n : HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

void ats_web_api_register(httpd_handle_t server)
{
    /* Bake this device's name into the page head before any handler can run.
 * Done here rather than lazily because every page needs it and
     * the config is already loaded by this point. */
    build_page_head(ats_web_server_config());

    static const httpd_uri_t routes[] = {
        { .uri = "/", .method = HTTP_GET, .handler = root_get_handler },
        { .uri = "/setup", .method = HTTP_POST, .handler = setup_post_handler },
        { .uri = "/settings", .method = HTTP_GET, .handler = settings_get_handler },
        { .uri = "/settings", .method = HTTP_POST, .handler = settings_post_handler },
        { .uri = "/service", .method = HTTP_GET, .handler = service_get_handler },
        { .uri = "/status", .method = HTTP_GET, .handler = status_page_get_handler },
        { .uri = "/api/state", .method = HTTP_GET, .handler = api_state_get_handler },
        { .uri = "/api/poll", .method = HTTP_POST, .handler = api_poll_post_handler },
        { .uri = "/api/test-alarm", .method = HTTP_POST, .handler = api_test_alarm_post_handler },
        { .uri = "/api/clear-latch", .method = HTTP_POST, .handler = api_clear_latch_post_handler },
        { .uri = "/reboot", .method = HTTP_POST, .handler = reboot_post_handler },
        { .uri = "/passthrough", .method = HTTP_POST, .handler = passthrough_post_handler },
        { .uri = "/passthrough/open", .method = HTTP_POST, .handler = passthrough_open_post_handler },
        { .uri = "/notify", .method = HTTP_GET, .handler = notify_get_handler },
        { .uri = "/notify/add", .method = HTTP_POST, .handler = notify_add_post_handler },
        { .uri = "/notify/update", .method = HTTP_POST, .handler = notify_update_post_handler },
        { .uri = "/notify/delete", .method = HTTP_POST, .handler = notify_delete_post_handler },
        { .uri = "/notify/toggle", .method = HTTP_POST, .handler = notify_toggle_post_handler },
        { .uri = "/notify/test", .method = HTTP_POST, .handler = notify_test_post_handler },
        { .uri = "/api/status", .method = HTTP_GET, .handler = status_get_handler },
        { .uri = "/api/config", .method = HTTP_GET, .handler = config_get_handler },
        { .uri = "/wifi-forget", .method = HTTP_POST, .handler = wifi_forget_post_handler },
        { .uri = "/ota", .method = HTTP_GET, .handler = firmware_get_handler },
        { .uri = "/api/ota", .method = HTTP_POST, .handler = api_ota_post_handler },
        { .uri = "/logs", .method = HTTP_GET, .handler = logs_get_handler },
        { .uri = "/api/log", .method = HTTP_GET, .handler = api_log_get_handler },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        /* Unchecked before 2026-08-15: a full handler table (httpd_config_t's
         * max_uri_handlers, web_server.c) makes this fail with no exception
         * and no log line of its own -- the route just silently never
         * exists, and every request to it 404s ("URI not found") with
         * nothing pointing back at the real cause. Found the hard way once
         * already (17 routes vs. a cap of 16); log it so the next off-by-one
         * is diagnosable from the boot log instead of a cold trail. */
        esp_err_t err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "failed to register route %s: %s", routes[i].uri, esp_err_to_name(err));
        }
    }
}
