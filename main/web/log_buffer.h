#pragma once

/* Fixed-slot ring buffer backing the live log viewer.
 * Deliberately N slots of L bytes each, not a packed
 * byte ring: a reader holding a sequence number needs no revalidation walk,
 * wrap-around can't corrupt a half-read entry, and "how many lines did I
 * miss" is arithmetic (`oldest - since - 1`) rather than bookkeeping. The
 * cost -- wasted bytes on short lines -- is the right trade for a bounded
 * diagnostic buffer, matching every other fixed-capacity structure in this
 * codebase (panel_model.c's zone/area/user arrays, notify_rules.c's rule
 * slots).
 *
 * Portable C, no ESP-IDF dependency -- the two lock macros below compile to
 * nothing off-target, so this whole module (wrap, truncation, sequence-gap
 * behaviour) is host-testable exactly like json_build.c and ats_sha256.c.
 * The ESP-IDF-only half of the live log viewer is log_capture.c, which
 * calls ats_log_buffer_append() from the esp_log_set_vprintf() hook -- see
 * that file's own header comment for why the hook itself must never call
 * anything that can block or allocate.
 */

#include <stddef.h>
#include <stdint.h>

#include "sdkconfig.h"

#ifndef CONFIG_ATS_LOG_SLOTS
#define CONFIG_ATS_LOG_SLOTS 96 /* default N -- Kconfig-tunable on real hardware */
#endif
#ifndef CONFIG_ATS_LOG_LINE_MAX
#define CONFIG_ATS_LOG_LINE_MAX 160 /* default L, including the NUL */
#endif

#define ATS_LOG_SLOTS    ((size_t)CONFIG_ATS_LOG_SLOTS)
#define ATS_LOG_LINE_MAX ((size_t)CONFIG_ATS_LOG_LINE_MAX)
#define ATS_LOG_TAG_MAX  16 /* fits every tag string this project's own log calls use, plus ESP-IDF's own longest ("esp_http_client") */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t seq;                  /* 1-based -- the first line ever appended is seq 1, so `since=0` means "everything" */
    uint32_t t_ms;                 /* caller-supplied monotonic ms-since-boot */
    char     level;                /* 'E'/'W'/'I'/'D'/'V', or '?' if the source line didn't parse */
    char     tag[ATS_LOG_TAG_MAX];
    char     msg[ATS_LOG_LINE_MAX];
} ats_log_line_t;

typedef void (*ats_log_line_cb_t)(const ats_log_line_t *line, void *ctx);

/* Spec's own signature is `(level, tag, msg)` with no timestamp -- but the
 * spec's own struct layout right above it requires one, and log_buffer.c
 * must stay ESP-IDF-free to be host-testable (an internal esp_timer_get_
 * time() call would break that). Deliberate divergence: the caller (log_
 * capture.c, which already has to touch ESP-IDF's clock for the "ms since
 * boot" the design notes asks for) supplies it, keeping this module a pure ring with
 * no time source of its own -- same split this project already uses for
 * panel_clock.c's injected now_cb rather than a direct clock call.
 *
 * Truncates `msg` to fit ATS_LOG_LINE_MAX with a trailing "..." (spec's own
 * "…") if too long; `tag` truncates silently (a cosmetic field only).
 * Takes a spinlock (portENTER_CRITICAL_SAFE) for the single memcpy that
 * publishes the new slot -- safe to call from any task, including one that
 * must never block, and from ISR context via ESP_EARLY_LOG*. */
void ats_log_buffer_append(char level, const char *tag, uint32_t t_ms, const char *msg);

/* Next sequence number that WILL be written -- i.e. one past the newest
 * currently-readable line. Starts at 1 (nothing appended yet). */
uint32_t ats_log_buffer_head(void);

/* Lowest sequence number still readable (overwritten slots are gone).
 * Equal to head() when the buffer is empty. */
uint32_t ats_log_buffer_oldest(void);

/* Calls `cb` once per line with seq > since_seq, oldest-first, in
 * ascending seq order, capped at `max_lines`. Returns the number of lines
 * delivered. `since_seq` before oldest()-1 is silently clamped to
 * oldest()-1 -- those lines are gone, not an error; compare the caller's
 * own `since_seq` against oldest() first if it needs to know how many were
 * lost (`oldest() - since_seq - 1`, floored at 0). */
size_t ats_log_buffer_read(uint32_t since_seq, size_t max_lines, ats_log_line_cb_t cb, void *ctx);

/* Test-only: returns the buffer to its just-booted empty state. Exposed
 * (rather than kept static-to-the-test-binary) because the ring is a single
 * static instance shared by every test case linked into one binary. */
void ats_log_buffer_reset(void);

#ifdef __cplusplus
}
#endif
