#include "web_server.h"

#include <string.h>

#include "ats_sha256.h"
#include "control_auth.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"

static const char *TAG = "web";

static httpd_handle_t s_server;
static ats_config_t   *s_cfg;

static int s_fail_count;
static int64_t s_window_start_us;

#define ATS_WEB_RATE_LIMIT_WINDOW_US (60LL * 1000000)
#define ATS_WEB_RATE_LIMIT_MAX       5

static void hex_encode(const uint8_t *in, size_t len, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = hex[in[i] >> 4];
        out[i * 2 + 1] = hex[in[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Returns the number of bytes decoded, or -1 on malformed input. */
static int hex_decode(const char *hex, uint8_t *out, size_t out_cap)
{
    size_t hex_len = strlen(hex);
    if (hex_len % 2 != 0 || hex_len / 2 > out_cap) {
        return -1;
    }
    for (size_t i = 0; i < hex_len / 2; i++) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return -1;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return (int)(hex_len / 2);
}

static int base64_value(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* Returns the number of bytes decoded, or -1 on malformed input. */
static int base64_decode(const char *in, uint8_t *out, size_t out_cap)
{
    size_t in_len = strlen(in);
    while (in_len > 0 && in[in_len - 1] == '=') {
        in_len--;
    }
    size_t out_len = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < in_len; i++) {
        int v = base64_value(in[i]);
        if (v < 0) {
            return -1;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out_len >= out_cap) {
                return -1;
            }
            out[out_len++] = (uint8_t)(acc >> bits);
        }
    }
    return (int)out_len;
}

/* SHA-256(salt_bytes || password), the design's stored form. */
static void hash_password(const char *password, const char *salt_hex, char out_hash_hex[65])
{
    uint8_t salt[16];
    int salt_len = hex_decode(salt_hex, salt, sizeof(salt));
    if (salt_len < 0) {
        salt_len = 0; /* malformed/empty salt -- still produces a deterministic (if weaker) hash rather than crashing */
    }

    uint8_t combined[16 + ATS_CFG_STR_MAX];
    memcpy(combined, salt, (size_t)salt_len);
    size_t pass_len = strlen(password);
    if (pass_len > ATS_CFG_STR_MAX - 1) {
        pass_len = ATS_CFG_STR_MAX - 1; /* web_api enforces this bound before it ever matters */
    }
    memcpy(combined + salt_len, password, pass_len);

    ats_sha256_hex(combined, (size_t)salt_len + pass_len, out_hash_hex);
}

void ats_web_set_password(ats_config_t *cfg, const char *password)
{
    uint8_t salt_bytes[16];
    esp_fill_random(salt_bytes, sizeof(salt_bytes));
    hex_encode(salt_bytes, sizeof(salt_bytes), cfg->web_pass_salt);
    hash_password(password, cfg->web_pass_salt, cfg->web_pass_hash);
}

/* Control user PIN -- same shape as ats_web_set_password()
 * above, but hashing itself lives in control_auth.c (portable, host-
 * tested): this function's only job is supplying the one thing that
 * module deliberately can't provide itself, real randomness. Bounds are the
 * caller's (web_settings.c's apply_control()) responsibility, same as every
 * other index this codebase hands across the ESP-IDF/portable boundary. */
void ats_web_set_control_user_pin(ats_config_t *cfg, unsigned idx, const char *pin)
{
    uint8_t salt_bytes[16];
    esp_fill_random(salt_bytes, sizeof(salt_bytes));
    ats_control_auth_hash_pin(pin, salt_bytes, cfg->control_users[idx].pin_hash, cfg->control_users[idx].pin_salt);
}

void ats_web_clear_control_user(ats_config_t *cfg, unsigned idx)
{
    memset(&cfg->control_users[idx], 0, sizeof(cfg->control_users[idx]));
}

static bool rate_limit_check_and_reset_if_stale(void)
{
    int64_t now = esp_timer_get_time();
    if (now - s_window_start_us > ATS_WEB_RATE_LIMIT_WINDOW_US) {
        s_window_start_us = now;
        s_fail_count = 0;
    }
    return s_fail_count >= ATS_WEB_RATE_LIMIT_MAX;
}

static void record_login_failure(void)
{
    rate_limit_check_and_reset_if_stale();
    s_fail_count++;
}

ats_web_auth_result_t ats_web_check_auth(httpd_req_t *req)
{
    if (s_cfg->web_pass_hash[0] == '\0') {
        return ATS_WEB_AUTH_NOT_PROVISIONED;
    }
    if (rate_limit_check_and_reset_if_stale()) {
        return ATS_WEB_AUTH_RATE_LIMITED;
    }

    char hdr[160];
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) != ESP_OK) {
        return ATS_WEB_AUTH_FAIL; /* no header at all -- not a wrong-password attempt, don't count it */
    }

    static const char prefix[] = "Basic ";
    if (strncmp(hdr, prefix, sizeof(prefix) - 1) != 0) {
        return ATS_WEB_AUTH_FAIL;
    }

    uint8_t decoded[96];
    int dec_len = base64_decode(hdr + sizeof(prefix) - 1, decoded, sizeof(decoded) - 1);
    if (dec_len <= 0) {
        record_login_failure();
        return ATS_WEB_AUTH_FAIL;
    }
    decoded[dec_len] = '\0';

    char *colon = strchr((char *)decoded, ':');
    if (!colon) {
        record_login_failure();
        return ATS_WEB_AUTH_FAIL;
    }
    const char *password = colon + 1;

    char hash[65];
    hash_password(password, s_cfg->web_pass_salt, hash);
    if (strcmp(hash, s_cfg->web_pass_hash) != 0) {
        record_login_failure();
        return ATS_WEB_AUTH_FAIL;
    }

    s_fail_count = 0; /* a successful login clears the window early */
    return ATS_WEB_AUTH_OK;
}

esp_err_t ats_web_send_auth_error(httpd_req_t *req, ats_web_auth_result_t result)
{
    if (result == ATS_WEB_AUTH_RATE_LIMITED) {
        httpd_resp_set_status(req, "429 Too Many Requests");
        return httpd_resp_send(req, "Too many failed logins -- wait a minute.", HTTPD_RESP_USE_STRLEN);
    }
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"ATS Connect\"");
    httpd_resp_set_status(req, "401 Unauthorized");
    return httpd_resp_send(req, "Unauthorized", HTTPD_RESP_USE_STRLEN);
}

httpd_handle_t ats_web_server_handle(void)
{
    return s_server;
}

ats_config_t *ats_web_server_config(void)
{
    return s_cfg;
}

esp_err_t ats_web_server_start(ats_config_t *cfg)
{
    s_cfg = cfg;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    /* default 8 is too tight once web_api's setup/config/status routes plus
     * later steps' (notify test, control, OTA) are all registered. Bumped
     * again 2026-08-15: the design's /logs + /api/log took the real count to
     * 17, one over the previous cap of 16 -- httpd_register_uri_handler()'s
     * return value wasn't checked in ats_web_api_register()'s registration
     * loop at the time, so the 17th (last, /api/log) call failed silently
     * and every request to it 404'd ("URI not found") with no error
     * anywhere in the boot log (that check is now in place, see
     * ats_web_api_register()'s own comment). Bumped again 2026-08-16:
 * the web UI split's /status, /api/state,
     * /api/poll, /settings (GET+POST) and /service take the real count to
     * 23; 28 is real headroom again, not just enough for today's count --
     * the array itself is a handful of pointers, so a spare slot costs
     * nothing and the design's near-miss is exactly what "just enough" cost
     * last time. */
    /* Raised 28 -> 32 on 2026-08-27 when /wifi-forget took the count to 27,
     * then 32 -> 40 the same day when step that change's three update-check routes
     * took it to 30. Two spare slots is the same 'just enough' that the design notes
     * already got caught by once, and the failure mode is the bad one: a
     * route that silently never registers and 404s with nothing pointing at
     * the cause (see the log line at the registration loop). A slot is a
     * handful of pointers. */
    config.max_uri_handlers = 40;
    config.uri_match_fn = httpd_uri_match_wildcard; /* web_portal's captive-portal probe redirects need this */
    config.stack_size = 12288; /* web_api's server-rendered HTML pages use several KB of local buffer per request -- notify_add_post_handler plus form_get's own 1.6 KB decode buffer is the deepest call */
    /* Real bug found on hardware 2026-08-14: the default max_open_sockets=7
     * -- per esp_http_server.h's own doc comment, "3 sockets are reserved
     * for internal working of the HTTP server" ON TOP of that -- meant httpd
     * alone could claim up to 10 sockets, the ENTIRE default
     * CONFIG_LWIP_MAX_SOCKETS=10 system-wide budget, leaving none for MQTT,
     * SNTP or mDNS (all already running) to grab a socket during their own
     * boot-time connect/resolve bursts. Confirmed against a real boot log:
     * a storm of "httpd_accept_conn: error in accept (23)" (errno 23 =
     * ENFILE, "file table overflow" -- confirmed against lwIP's own
     * errno.h, not assumed) right after MQTT connected, self-resolving once
     * things settled -- a device is single-admin (this dashboard has no
     * multi-user concept anywhere), so 7 concurrent HTTP connections was
     * never a real requirement; 4 comfortably covers a browser tab plus a
     * stray keep-alive/retry. See sdkconfig.defaults for the other half of
     * this fix (CONFIG_LWIP_MAX_SOCKETS bumped for headroom regardless). */
    config.max_open_sockets = 4;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "web server started on port %d", config.server_port);
    return ESP_OK;
}

void ats_web_server_stop(void)
{
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
}
