/* json_build.c's escaping and cursor-based builder. */

#include <string.h>

#include "json_build.h"
#include "test_util.h"

static void test_escape_plain(void)
{
    char out[32];
    size_t n = ats_json_escape("Hall Closet", out, sizeof(out));
    EXPECT(strcmp(out, "Hall Closet") == 0);
    EXPECT_EQ_U(n, strlen("Hall Closet"));
}

static void test_escape_quote_and_backslash(void)
{
    char out[32];
    ats_json_escape("say \"hi\" \\ bye", out, sizeof(out));
    EXPECT(strcmp(out, "say \\\"hi\\\" \\\\ bye") == 0);
}

static void test_escape_control_char(void)
{
    char in[3] = { 'a', 0x01, 'b' };
    char in_str[4];
    memcpy(in_str, in, 3);
    in_str[3] = '\0';
    char out[32];
    ats_json_escape(in_str, out, sizeof(out));
    EXPECT(strcmp(out, "a\\u0001b") == 0);
}

static void test_escape_null_input(void)
{
    char out[8] = "garbage";
    size_t n = ats_json_escape(NULL, out, sizeof(out));
    EXPECT_EQ_U(n, 0);
    EXPECT(strcmp(out, "") == 0);
}

static void test_escape_truncation_no_partial_escape(void)
{
    /* "a\x01" needs 1 + 6 = 7 bytes + NUL = 8. A cap of 7 can't fit the
     * full  escape -- must stop before emitting a partial one. */
    char in[3] = { 'a', 0x01, '\0' };
    char out[7];
    ats_json_escape(in, out, sizeof(out));
    EXPECT(strcmp(out, "a") == 0); /* the whole  sequence dropped, not truncated mid-escape */
}

static void test_buf_basic(void)
{
    char out[64];
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, sizeof(out));
    ats_json_appendf(&jb, "{\"a\":%d,", 1);
    ats_json_appendf(&jb, "\"b\":\"%s\"}", "x");
    size_t n = ats_json_buf_finish(&jb);
    EXPECT(strcmp(out, "{\"a\":1,\"b\":\"x\"}") == 0);
    EXPECT_EQ_U(n, strlen(out));
}

static void test_buf_overflow_reports_failure(void)
{
    char out[8];
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, sizeof(out));
    ats_json_appendf(&jb, "{\"a\":\"this is way too long to fit\"}");
    size_t n = ats_json_buf_finish(&jb);
    EXPECT_EQ_U(n, 0);
    EXPECT(strcmp(out, "") == 0);
}

static void test_buf_overflow_makes_further_appends_noop(void)
{
    char out[8];
    ats_json_buf_t jb;
    ats_json_buf_init(&jb, out, sizeof(out));
    ats_json_appendf(&jb, "0123456789"); /* overflows immediately */
    ats_json_appendf(&jb, "more");       /* must not crash or corrupt anything */
    size_t n = ats_json_buf_finish(&jb);
    EXPECT_EQ_U(n, 0);
}

int main(void)
{
    test_escape_plain();
    test_escape_quote_and_backslash();
    test_escape_control_char();
    test_escape_null_input();
    test_escape_truncation_no_partial_escape();
    test_buf_basic();
    test_buf_overflow_reports_failure();
    test_buf_overflow_makes_further_appends_noop();
    return test_summary("test_json_build");
}
