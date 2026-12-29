#pragma once

/* Minimal JSON string escaping and cursor-based building -- not a general
 * serializer. Every payload this product emits (the design's event
 * JSON, the design's HA discovery configs) is flat-to-one-level-nested with a
 * known, fixed set of keys; the only genuinely untrusted content is
 * panel-supplied text (zone/area/user names, from the word table)
 * dropped into string values. Hand-built with snprintf plus an
 * escape function is simpler and has fewer moving parts than pulling in a
 * JSON library for that one job.
 *
 * Portable C, no ESP-IDF dependency, host-testable.
 */

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Copies `in` into `out` with '"', '\\' and control characters (<0x20)
 * escaped per JSON's rules (control chars as \u00XX, the rest as \" \\).
 * NUL-terminates `out` always (even if `in` is NULL, giving ""). Truncates
 * safely at a full escape sequence boundary if `out_cap` is too small --
 * never emits a partial \u00 escape. Returns the number of bytes written
 * to `out`, excluding the NUL (matches snprintf's convention closely
 * enough for callers that just want to know "did it fit": compare against
 * out_cap - 1). */
size_t ats_json_escape(const char *in, char *out, size_t out_cap);

/* Cursor-based append for building a JSON object across several calls
 * (mqtt_publish.c's event payload, mqtt_discovery.c's HA configs both have
 * conditional/repeated pieces that don't fit one snprintf). A truncated
 * JSON payload is invalid either way, so there's no "graceful partial" --
 * once anything doesn't fit, every subsequent ats_json_appendf() becomes a
 * silent no-op, and ats_json_buf_finish() reports the failure by returning
 * 0. Callers should just size buffers generously; these payloads are small
 * and bounded. */
typedef struct {
    char   *buf;
    size_t  cap;
    size_t  pos;
    bool    overflow;
} ats_json_buf_t;

void ats_json_buf_init(ats_json_buf_t *jb, char *buf, size_t cap);

/* snprintf-style append at the current cursor. No-op once overflow has
 * already happened. */
void ats_json_appendf(ats_json_buf_t *jb, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

/* Returns the total length written, or 0 (and sets buf[0] = '\0') if the
 * buffer overflowed at any point. */
size_t ats_json_buf_finish(ats_json_buf_t *jb);

#ifdef __cplusplus
}
#endif
