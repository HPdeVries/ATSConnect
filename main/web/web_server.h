#pragma once

/* HTTP server lifecycle + auth (`web/`). One httpd
 * instance shared by web_api.c (routes) and web_portal.c (the 404->"/"
 * catch-all + DNS hijack); this module owns the handle and the auth/rate-
 * limiting logic common to every protected route.
 *
 * Auth is HTTP Basic, not a session/cookie scheme (the design notes requires *a*
 * password gate and a 5/min rate limit, not a particular mechanism) --
 * every protected request re-sends the password, which needs no server-side
 * session state and lets the browser's own native login prompt do the UI.
 * Consistent with the design's own plain-HTTP-for-v1 acceptance.
 *
 * ESP-IDF only (esp_http_server has no host stub). ats_sha256.c, the one
 * piece of real logic here, is host-tested separately.
 */

#include <stdbool.h>

#include "app_config.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts httpd and remembers `cfg` (not copied -- must outlive the server;
 * main.c's static s_cfg does) for auth checks and for web_api/web_portal to
 * read/mutate via ats_web_server_config(). */
esp_err_t ats_web_server_start(ats_config_t *cfg);
void ats_web_server_stop(void);

httpd_handle_t ats_web_server_handle(void);
ats_config_t *ats_web_server_config(void);

typedef enum {
    ATS_WEB_AUTH_OK,
    ATS_WEB_AUTH_FAIL,
    ATS_WEB_AUTH_RATE_LIMITED,
    ATS_WEB_AUTH_NOT_PROVISIONED, /* no web_pass_hash set yet -- every route is open (setup only) */
} ats_web_auth_result_t;

/* Checks the request's `Authorization: Basic` header (if any) against the
 * stored hash. Also true (ATS_WEB_AUTH_NOT_PROVISIONED) when no password has
 * been set yet, so the initial /api/setup call needs no credentials -- the
 * device is only reachable via its own isolated AP at that point. */
ats_web_auth_result_t ats_web_check_auth(httpd_req_t *req);

/* Sends the matching 401 (with WWW-Authenticate) or 429 response for a
 * non-OK ats_web_check_auth() result. Caller returns its handler right
 * after calling this. */
esp_err_t ats_web_send_auth_error(httpd_req_t *req, ats_web_auth_result_t result);

/* Generates a fresh random salt and writes cfg->web_pass_hash/web_pass_salt
 * for `password`. Caller (web_api) still owns calling ats_config_save(). */
void ats_web_set_password(ats_config_t *cfg, const char *password);

/* Same shape, for one of the 5 control users' PINs
 *  -- caller (web_api) must validate with
 * ats_control_auth_pin_valid() first; this function doesn't. `idx` is
 * 0..ATS_CONTROL_MAX_USERS-1. Clearing resets the whole slot (name, hash,
 * salt, area_mask) back to unused, which is what control_auth.h's own
 * "pin_hash[0]=='\0' = slot unused" contract checks for. Caller still owns
 * calling ats_config_save_control_users() either way. */
void ats_web_set_control_user_pin(ats_config_t *cfg, unsigned idx, const char *pin);
void ats_web_clear_control_user(ats_config_t *cfg, unsigned idx);

#ifdef __cplusplus
}
#endif
