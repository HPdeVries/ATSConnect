#include "log_buffer.h"

#include <string.h>

/* ESP_PLATFORM is defined by every ESP-IDF build (tools/cmake/build.cmake)
 * and by nothing in the plain-cc host build -- the same signal test/host/
 * sdkconfig.h's own header comment describes for CONFIG_ATS_ENABLE_CONTROL,
 * used here instead to keep this file free of any ESP-IDF header on the
 * host build. Off-target, both macros compile to nothing: a spinlock isn't
 * needed for a single-threaded test binary, and the whole point (per this
 * file's own header comment) is that the ring's logic is exercised for real
 * by the host suite, not stubbed out. */
#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
#define ATS_LOG_BUF_LOCK()   portENTER_CRITICAL_SAFE(&s_lock)
#define ATS_LOG_BUF_UNLOCK() portEXIT_CRITICAL_SAFE(&s_lock)
#else
#define ATS_LOG_BUF_LOCK()
#define ATS_LOG_BUF_UNLOCK()
#endif

static ats_log_line_t s_lines[ATS_LOG_SLOTS];
static uint32_t       s_next_seq = 1;

static void copy_truncated(char *dst, size_t dst_cap, const char *src)
{
    size_t len = strlen(src);
    if (len < dst_cap) {
        memcpy(dst, src, len + 1);
        return;
    }
    /* Too long -- truncate and mark it. dst_cap is always
     * comfortably larger than strlen("...") + 1 for both tag and msg, so no
     * further bounds check is needed here. */
    size_t keep = dst_cap - 1 - 3;
    memcpy(dst, src, keep);
    memcpy(dst + keep, "...", 3);
    dst[dst_cap - 1] = '\0';
}

void ats_log_buffer_append(char level, const char *tag, uint32_t t_ms, const char *msg)
{
    ats_log_line_t line;
    line.seq = 0; /* assigned under the lock below */
    line.t_ms = t_ms;
    line.level = level;
    copy_truncated(line.tag, sizeof(line.tag), tag ? tag : "");
    copy_truncated(line.msg, sizeof(line.msg), msg ? msg : "");

    ATS_LOG_BUF_LOCK();
    line.seq = s_next_seq++;
    s_lines[(line.seq - 1) % ATS_LOG_SLOTS] = line;
    ATS_LOG_BUF_UNLOCK();
}

uint32_t ats_log_buffer_head(void)
{
    uint32_t head;
    ATS_LOG_BUF_LOCK();
    head = s_next_seq;
    ATS_LOG_BUF_UNLOCK();
    return head;
}

uint32_t ats_log_buffer_oldest(void)
{
    uint32_t head = ats_log_buffer_head();
    uint32_t written = head - 1; /* total lines ever appended */
    if (written <= ATS_LOG_SLOTS) {
        return written == 0 ? head : 1;
    }
    return head - (uint32_t)ATS_LOG_SLOTS;
}

size_t ats_log_buffer_read(uint32_t since_seq, size_t max_lines, ats_log_line_cb_t cb, void *ctx)
{
    uint32_t head = ats_log_buffer_head();
    uint32_t oldest = ats_log_buffer_oldest();
    uint32_t start = since_seq + 1;
    if (start < oldest) {
        start = oldest;
    }

    size_t delivered = 0;
    for (uint32_t seq = start; seq < head && delivered < max_lines; seq++) {
        ats_log_line_t line;
        ATS_LOG_BUF_LOCK();
        line = s_lines[(seq - 1) % ATS_LOG_SLOTS];
        ATS_LOG_BUF_UNLOCK();
        cb(&line, ctx);
        delivered++;
    }
    return delivered;
}

void ats_log_buffer_reset(void)
{
    ATS_LOG_BUF_LOCK();
    s_next_seq = 1;
    memset(s_lines, 0, sizeof(s_lines));
    ATS_LOG_BUF_UNLOCK();
}
