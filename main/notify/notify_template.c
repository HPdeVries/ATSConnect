#include "notify_template.h"

#include <stdbool.h>
#include <string.h>

#include "json_build.h"

/* RFC 3986 "unreserved" characters (ALPHA / DIGIT / "-" / "." / "_" / "~")
 * pass through unescaped; everything else becomes %XX. Deliberately NOT the
 * older application/x-www-form-urlencoded convention of encoding space as
 * '+' -- %20 is accepted everywhere modern (both as a URL query value and a
 * form body value), so one encoder serves both targets without a mode flag
 * of its own. Same truncate-safely contract as ats_json_escape(): always
 * NUL-terminated, returns the length written. */
static size_t url_encode(const char *in, char *out, size_t out_cap)
{
    static const char hex[] = "0123456789ABCDEF";
    if (out_cap == 0) {
        return 0;
    }
    if (in == NULL) {
        out[0] = '\0';
        return 0;
    }

    size_t o = 0;
    for (size_t i = 0; in[i] != '\0'; i++) {
        unsigned char c = (unsigned char)in[i];
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                           (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~';
        size_t need = unreserved ? 1 : 3;
        if (o + need >= out_cap) {
            break; /* wouldn't fit -- stop here, same truncate-safely behaviour as ats_json_escape() */
        }
        if (unreserved) {
            out[o++] = (char)c;
        } else {
            out[o++] = '%';
            out[o++] = hex[(c >> 4) & 0x0F];
            out[o++] = hex[c & 0x0F];
        }
    }
    out[o] = '\0';
    return o;
}

static const char *lookup(const ats_notify_template_vars_t *v, const char *name, size_t len)
{
#define MATCH(lit) (len == sizeof(lit) - 1 && memcmp(name, lit, len) == 0)
    if (MATCH("device_id")) return v->device_id;
    if (MATCH("device_name")) return v->device_name;
    if (MATCH("ts")) return v->ts;
    if (MATCH("ts_epoch")) return v->ts_epoch;
    if (MATCH("event_name")) return v->event_name;
    if (MATCH("event_class")) return v->event_class;
    if (MATCH("area")) return v->area;
    if (MATCH("area_id")) return v->area_id;
    if (MATCH("area_name")) return v->area_name;
    if (MATCH("zone")) return v->zone;
    if (MATCH("zone_id")) return v->zone_id;
    if (MATCH("zone_name")) return v->zone_name;
    if (MATCH("user")) return v->user;
    if (MATCH("user_id")) return v->user_id;
    if (MATCH("user_name")) return v->user_name;
    if (MATCH("panel_firmware")) return v->panel_firmware;
#undef MATCH
    return NULL;
}

void ats_notify_template_render(const char *tmpl, const ats_notify_template_vars_t *vars,
                                 ats_notify_escape_t escape_mode, char *out, size_t out_cap)
{
    size_t oi = 0;
    const char *p = tmpl;

    while (*p != '\0' && oi + 1 < out_cap) {
        if (p[0] == '{' && p[1] == '{') {
            const char *close = strstr(p + 2, "}}");
            if (!close) {
                out[oi++] = *p++;
                continue;
            }
            const char *name = p + 2;
            size_t name_len = (size_t)(close - name);

            const char *value = lookup(vars, name, name_len);
            char escaped[256];
            if (escape_mode == ATS_NOTIFY_ESCAPE_URL) {
                url_encode(value, escaped, sizeof(escaped));
            } else {
                ats_json_escape(value, escaped, sizeof(escaped));
            }

            size_t vlen = strlen(escaped);
            size_t room = out_cap - 1 - oi;
            size_t copy = vlen < room ? vlen : room;
            memcpy(out + oi, escaped, copy);
            oi += copy;

            p = close + 2;
        } else {
            out[oi++] = *p++;
        }
    }
    out[oi] = '\0';
}
