/* Host tests for log_buffer.c -- the live log viewer's ring buffer.
 * The lock macros compile to
 * nothing off-target (log_buffer.c's own top comment), so this exercises
 * the real append/read/wrap logic, not a stub. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "log_buffer.h"

typedef struct {
    ats_log_line_t lines[ATS_LOG_SLOTS * 2];
    size_t         count;
} collected_t;

static void collect_cb(const ats_log_line_t *line, void *ctx)
{
    collected_t *c = ctx;
    assert(c->count < ATS_LOG_SLOTS * 2);
    c->lines[c->count++] = *line;
}

static void test_empty_buffer(void)
{
    ats_log_buffer_reset();
    assert(ats_log_buffer_head() == 1);
    assert(ats_log_buffer_oldest() == 1); /* equal to head() when empty */

    collected_t c = {0};
    size_t n = ats_log_buffer_read(0, 32, collect_cb, &c);
    assert(n == 0 && c.count == 0);
    printf("ok empty_buffer\n");
}

static void test_basic_append_and_read(void)
{
    ats_log_buffer_reset();
    ats_log_buffer_append('I', "main", 1000, "booting");
    ats_log_buffer_append('W', "ats_uart", 1050, "no reply, retrying");
    ats_log_buffer_append('E', "panel_session", 1100, "backoff");

    assert(ats_log_buffer_head() == 4);
    assert(ats_log_buffer_oldest() == 1);

    collected_t c = {0};
    size_t n = ats_log_buffer_read(0, 32, collect_cb, &c);
    assert(n == 3 && c.count == 3);

    assert(c.lines[0].seq == 1 && c.lines[0].t_ms == 1000 && c.lines[0].level == 'I');
    assert(strcmp(c.lines[0].tag, "main") == 0);
    assert(strcmp(c.lines[0].msg, "booting") == 0);

    assert(c.lines[1].seq == 2 && c.lines[1].level == 'W');
    assert(strcmp(c.lines[1].tag, "ats_uart") == 0);

    assert(c.lines[2].seq == 3 && c.lines[2].level == 'E');

    /* Reading again with since=head-1's last seq returns nothing new. */
    collected_t c2 = {0};
    n = ats_log_buffer_read(3, 32, collect_cb, &c2);
    assert(n == 0);
    printf("ok basic_append_and_read\n");
}

static void test_truncation(void)
{
    ats_log_buffer_reset();
    char long_tag[64];
    memset(long_tag, 'x', sizeof(long_tag) - 1);
    long_tag[sizeof(long_tag) - 1] = '\0';

    char long_msg[ATS_LOG_LINE_MAX * 2];
    memset(long_msg, 'a', sizeof(long_msg) - 1);
    long_msg[sizeof(long_msg) - 1] = '\0';

    ats_log_buffer_append('D', long_tag, 1, long_msg);

    collected_t c = {0};
    ats_log_buffer_read(0, 1, collect_cb, &c);
    assert(c.count == 1);
    /* Truncated, NUL-terminated, and ends in the "..." marker. */
    assert(strlen(c.lines[0].tag) == ATS_LOG_TAG_MAX - 1);
    assert(strcmp(c.lines[0].tag + ATS_LOG_TAG_MAX - 1 - 3, "...") == 0);
    assert(strlen(c.lines[0].msg) == ATS_LOG_LINE_MAX - 1);
    assert(strcmp(c.lines[0].msg + ATS_LOG_LINE_MAX - 1 - 3, "...") == 0);
    printf("ok truncation\n");
}

static void test_short_line_not_touched(void)
{
    ats_log_buffer_reset();
    ats_log_buffer_append('I', "t", 1, "short");
    collected_t c = {0};
    ats_log_buffer_read(0, 1, collect_cb, &c);
    assert(strcmp(c.lines[0].msg, "short") == 0); /* no trailing "..." on a line that fits */
    printf("ok short_line_not_touched\n");
}

static void test_wrap_and_oldest(void)
{
    ats_log_buffer_reset();
    /* Fill exactly N slots -- nothing evicted yet. */
    for (size_t i = 0; i < ATS_LOG_SLOTS; i++) {
        ats_log_buffer_append('I', "t", (uint32_t)i, "line");
    }
    assert(ats_log_buffer_head() == ATS_LOG_SLOTS + 1);
    assert(ats_log_buffer_oldest() == 1);

    /* One more append evicts exactly the oldest slot. */
    ats_log_buffer_append('I', "t", 999, "one-more");
    assert(ats_log_buffer_head() == ATS_LOG_SLOTS + 2);
    assert(ats_log_buffer_oldest() == 2);

    collected_t c = {0};
    size_t n = ats_log_buffer_read(0, (size_t)(ATS_LOG_SLOTS * 2), collect_cb, &c);
    /* since=0 is clamped up to oldest()-1, so only the surviving window
     * comes back, not the evicted seq 1. */
    assert(n == ATS_LOG_SLOTS);
    assert(c.lines[0].seq == 2);
    assert(c.lines[ATS_LOG_SLOTS - 1].seq == ATS_LOG_SLOTS + 1);
    assert(strcmp(c.lines[ATS_LOG_SLOTS - 1].msg, "one-more") == 0);
    printf("ok wrap_and_oldest\n");
}

static void test_max_lines_cap(void)
{
    ats_log_buffer_reset();
    for (int i = 0; i < 10; i++) {
        ats_log_buffer_append('I', "t", (uint32_t)i, "line");
    }
    collected_t c = {0};
    size_t n = ats_log_buffer_read(0, 4, collect_cb, &c);
    assert(n == 4 && c.count == 4);
    assert(c.lines[0].seq == 1 && c.lines[3].seq == 4);
    printf("ok max_lines_cap\n");
}

/* The client's own "N lines lost" gap marker is computed as
 * oldest() > since+1 -- this pins the exact arithmetic a caller (the /api/
 * log handler) needs to get right to report a correct "dropped" count. */
static void test_dropped_count_arithmetic(void)
{
    ats_log_buffer_reset();
    for (size_t i = 0; i < ATS_LOG_SLOTS + 10; i++) {
        ats_log_buffer_append('I', "t", (uint32_t)i, "line");
    }
    uint32_t oldest = ats_log_buffer_oldest();
    assert(oldest == 11); /* seq 1..10 evicted */

    uint32_t since = 0;
    uint32_t dropped = (since + 1 < oldest) ? (oldest - since - 1) : 0;
    assert(dropped == 10);

    /* A caller whose since is already within the retained window sees no
     * drop. */
    since = oldest; /* one behind the oldest retained line's own seq minus... */
    dropped = (since + 1 < oldest) ? (oldest - since - 1) : 0;
    assert(dropped == 0);
    printf("ok dropped_count_arithmetic\n");
}

int main(void)
{
    test_empty_buffer();
    test_basic_append_and_read();
    test_truncation();
    test_short_line_not_touched();
    test_wrap_and_oldest();
    test_max_lines_cap();
    test_dropped_count_arithmetic();
    printf("all tests passed\n");
    return 0;
}
