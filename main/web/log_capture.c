#include "log_capture.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "log_buffer.h"

static vprintf_like_t s_original_vprintf;
static volatile bool  s_in_hook; /* reentrancy guard -- see this file's header comment */

/* ESP-IDF's own composed line looks like "I (12345) tag: message\n" (colour
 * codes only if CONFIG_LOG_COLORS is on, which defaults off in this
 * checkout -- esp-idf/components/log/Kconfig.format -- so no ANSI stripping
 * is implemented here; a line that doesn't match this shape just falls
 * through to the "whole line as msg, no tag" branch below instead of
 * crashing or mis-parsing). `line` is modified in place (the trailing
 * newline is trimmed). */
static void parse_and_store(char *line, uint32_t t_ms)
{
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
        line[--len] = '\0';
    }

    char level = line[0] ? line[0] : '?';
    const char *tag = "";
    const char *msg = line;

    char *paren_close = strchr(line, ')');
    if (paren_close && paren_close[1] == ' ') {
        char *after = paren_close + 2;
        char *colon = strstr(after, ": ");
        if (colon) {
            *colon = '\0'; /* after now holds just the tag, NUL-terminated in place */
            tag = after;
            msg = colon + 2;
        }
    }

    ats_log_buffer_append(level, tag, t_ms, msg);
}

static int ats_log_vprintf(const char *fmt, va_list args)
{
    va_list copy;
    va_copy(copy, args);
    /* The real console output first, with the untouched original va_list --
     * per this file's own header, the console must never go dead because of
     * this hook. */
    int ret = s_original_vprintf(fmt, args);

    if (!s_in_hook) {
        s_in_hook = true;
        char line[200]; /* stack local -- safe even on the ~4KB main task */
        int n = vsnprintf(line, sizeof(line), fmt, copy);
        if (n > 0) {
            parse_and_store(line, (uint32_t)(esp_timer_get_time() / 1000));
        }
        s_in_hook = false;
    }
    va_end(copy);

    return ret;
}

void ats_log_capture_install(void)
{
    s_original_vprintf = esp_log_set_vprintf(ats_log_vprintf);
}
