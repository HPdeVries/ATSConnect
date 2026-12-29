#include "notify_http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "notify";

#define QUEUE_DEPTH 32 /* */

static QueueHandle_t s_queue;
static volatile bool s_paused; /* OTA's own interlock */
static volatile uint32_t s_failure_count;
static volatile uint32_t s_overflow_count;
static char              s_last_error[96];
static ats_notify_failure_cb_t s_failure_cb;
static void                    *s_failure_cb_ctx;

static void record_failure(const char *error)
{
    s_failure_count++;
    strlcpy(s_last_error, error, sizeof(s_last_error));
    ESP_LOGW(TAG, "delivery failed after retries: %s (total failures: %u)", s_last_error,
             (unsigned)s_failure_count);
    if (s_failure_cb) {
        s_failure_cb(s_failure_count, s_last_error, s_failure_cb_ctx);
    }
}

/* One HTTP attempt. Returns true on a 2xx response. */
static bool attempt_once(const ats_notify_delivery_t *d, int *status_out)
{
    esp_http_client_config_t cfg = {
        .url = d->url,
        .method = (strcmp(d->method, "GET") == 0) ? HTTP_METHOD_GET : HTTP_METHOD_POST,
        .timeout_ms = 10000, /* */
        .crt_bundle_attach = esp_crt_bundle_attach,
        /* Disable esp_http_client's own built-in retry-on-401: this
         * project already sends Basic/Bearer/custom-header auth
         * preemptively (below), and deliver_with_retries() already owns
         * retry/backoff at the application level -- a second, internal
         * retry loop is redundant at best. Worse, without this it's actively
         * harmful: this SDK build only compiles in the Digest variant of
         * esp_http_client's 401 auto-retry (CONFIG_ESP_HTTP_CLIENT_ENABLE_
         * BASIC_AUTH defaults off), so a real 401 from a Basic-auth
         * endpoint (confirmed against Twilio's REST API, which rejects bad
         * Account SID/Auth Token credentials this way) makes it log "This
         * authentication method is not supported" and return
         * ESP_ERR_NOT_SUPPORTED instead of just handing back the 401 --
         * masking a credentials problem as a firmware bug. -1 disables the
         * internal retry entirely, so esp_http_client_perform() fails fast
         * and status_out below can report the real status code. */
        .max_authorization_retries = -1,
    };
    if (d->auth_type == ATS_NOTIFY_AUTH_BASIC) {
        cfg.username = d->auth_user;
        cfg.password = d->auth_pass;
        cfg.auth_type = HTTP_AUTH_TYPE_BASIC;
    }

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        *status_out = -1;
        return false;
    }

    esp_http_client_set_header(client, "Content-Type",
        d->body_type == ATS_NOTIFY_BODY_FORM ? "application/x-www-form-urlencoded" : "application/json");
    if (d->auth_type == ATS_NOTIFY_AUTH_BEARER && d->auth_token[0] != '\0') {
        char hdr[80];
        snprintf(hdr, sizeof(hdr), "Bearer %s", d->auth_token);
        esp_http_client_set_header(client, "Authorization", hdr);
    } else if (d->auth_type == ATS_NOTIFY_AUTH_HEADER && d->auth_header_name[0] != '\0') {
        esp_http_client_set_header(client, d->auth_header_name, d->auth_token);
    }

    if (cfg.method == HTTP_METHOD_POST) {
        esp_http_client_set_post_field(client, d->body, (int)strlen(d->body));
    }

    esp_err_t err = esp_http_client_perform(client);
    bool ok = false;
    if (err == ESP_OK) {
        *status_out = esp_http_client_get_status_code(client);
        ok = (*status_out >= 200 && *status_out < 300);
    } else {
        /* esp_http_client_perform() can fail the transaction (e.g. its own
         * internal 401 handling, above) even though a real HTTP response
         * with a real status code was already received -- report that
         * status rather than masking a server-side rejection (wrong
         * credentials, etc.) as an opaque transport error. Only a genuine
         * transport failure (DNS/TCP/TLS, never got a response at all)
         * leaves status_code at its per-request -1 default. */
        int code = esp_http_client_get_status_code(client);
        *status_out = code;
        if (code > 0) {
            ESP_LOGW(TAG, "'%s' -> %s: HTTP %d (%s)", d->rule_name, d->url, code, esp_err_to_name(err));
        } else {
            ESP_LOGW(TAG, "'%s' -> %s: %s", d->rule_name, d->url, esp_err_to_name(err));
        }
    }

    esp_http_client_cleanup(client);
    return ok;
}

static void deliver_with_retries(const ats_notify_delivery_t *d)
{
    int status = -1;
    for (uint8_t attempt = 0; attempt <= d->retry_count; attempt++) {
        if (attempt_once(d, &status)) {
            ESP_LOGI(TAG, "'%s' delivered (HTTP %d, attempt %u/%u)", d->rule_name, status,
                     (unsigned)attempt + 1, (unsigned)d->retry_count + 1);
            return;
        }
        if (attempt < d->retry_count) {
            uint32_t backoff = (uint32_t)d->retry_backoff_ms * (1u << attempt); /* exponential */
            ESP_LOGW(TAG, "'%s' attempt %u/%u failed (HTTP %d) -- retrying in %u ms", d->rule_name,
                     (unsigned)attempt + 1, (unsigned)d->retry_count + 1, status, (unsigned)backoff);
            vTaskDelay(pdMS_TO_TICKS(backoff));
        }
    }

    char err[96];
    snprintf(err, sizeof(err), "'%s': HTTP %d after %u attempt(s)", d->rule_name, status,
             (unsigned)d->retry_count + 1);
    record_failure(err);
}

static void notify_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (s_paused) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        ats_notify_delivery_t *d = NULL;
        if (xQueueReceive(s_queue, &d, pdMS_TO_TICKS(200)) != pdTRUE || d == NULL) {
            continue;
        }
        if (s_paused) {
            /* Paused in the narrow window between the check above and this
             * dequeue -- push back to the front rather than deliver during
             * OTA or drop a possibly-real alarm notification. */
            xQueueSendToFront(s_queue, &d, 0);
            continue;
        }
        deliver_with_retries(d);
        free(d);
    }
}

void ats_notify_http_init(void)
{
    /* log the exact resource and restart rather than
     * continue with a NULL queue every enqueue/dequeue call below assumes
     * exists. */
    s_queue = xQueueCreate(QUEUE_DEPTH, sizeof(ats_notify_delivery_t *));
    if (!s_queue) {
        ESP_LOGE(TAG, "out of memory creating s_queue -- restarting");
        esp_restart();
    }
    if (xTaskCreate(notify_task, "notify", 6144, NULL, 5, NULL) != pdPASS) { /* */
        ESP_LOGE(TAG, "out of memory creating task 'notify' -- restarting");
        esp_restart();
    }
}

void ats_notify_http_set_failure_cb(ats_notify_failure_cb_t cb, void *ctx)
{
    s_failure_cb = cb;
    s_failure_cb_ctx = ctx;
}

void ats_notify_http_pause(void)
{
    s_paused = true;
}

void ats_notify_http_resume(void)
{
    s_paused = false;
}

void ats_notify_http_enqueue(const ats_notify_delivery_t *d)
{
    ats_notify_delivery_t *copy = malloc(sizeof(*copy));
    if (!copy) {
        ESP_LOGE(TAG, "enqueue: out of memory");
        return;
    }
    *copy = *d;

    if (xQueueSend(s_queue, &copy, 0) == pdTRUE) {
        return;
    }

    /* Full: drop the oldest queued item to make room rather than dropping
     * this new one -- the design's "on overflow drop oldest". */
    ats_notify_delivery_t *oldest = NULL;
    if (xQueueReceive(s_queue, &oldest, 0) == pdTRUE) {
        free(oldest);
        s_overflow_count++;
    }
    if (xQueueSend(s_queue, &copy, 0) != pdTRUE) {
        /* Lost a race with another producer (web_api's Test button can
         * enqueue concurrently with a live event) -- rare, and dropping
         * this one is the same "oldest wins" direction as the normal case. */
        free(copy);
        s_overflow_count++;
    }
}

uint32_t ats_notify_http_failure_count(void)
{
    return s_failure_count;
}

uint32_t ats_notify_http_overflow_count(void)
{
    return s_overflow_count;
}

const char *ats_notify_http_last_error(void)
{
    return s_last_error;
}
