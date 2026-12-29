#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "notify_template.h"

static ats_notify_template_vars_t sample_vars(void)
{
    ats_notify_template_vars_t v;
    memset(&v, 0, sizeof(v));
    v.device_id = "atsc-a4c1f8";
    v.event_name = "area-armed";
    v.area_name = "Verdieping";
    return v;
}

static void test_basic_substitution(void)
{
    ats_notify_template_vars_t v = sample_vars();
    char out[256];
    ats_notify_template_render("{\"device\":\"{{device_id}}\",\"event\":\"{{event_name}}\"}", &v,
                                ATS_NOTIFY_ESCAPE_JSON, out, sizeof(out));
    assert(strcmp(out, "{\"device\":\"atsc-a4c1f8\",\"event\":\"area-armed\"}") == 0);
    printf("ok basic substitution\n");
}

static void test_unknown_var_renders_empty(void)
{
    ats_notify_template_vars_t v = sample_vars();
    char out[64];
    ats_notify_template_render("[{{nonexistent}}]", &v, ATS_NOTIFY_ESCAPE_JSON, out, sizeof(out));
    assert(strcmp(out, "[]") == 0);
    printf("ok unknown variable renders empty\n");
}

static void test_json_escaping_of_values(void)
{
    ats_notify_template_vars_t v = sample_vars();
    v.zone_name = "Hall \"Closet\"";
    char out[128];
    ats_notify_template_render("{\"zone\":\"{{zone_name}}\"}", &v, ATS_NOTIFY_ESCAPE_JSON, out, sizeof(out));
    assert(strcmp(out, "{\"zone\":\"Hall \\\"Closet\\\"\"}") == 0);
    printf("ok JSON-escapes substituted values\n");
}

static void test_literal_text_untouched(void)
{
    ats_notify_template_vars_t v = sample_vars();
    char out[64];
    /* the template's own braces/quotes are never escaped, only substituted values are */
    ats_notify_template_render("plain \"text\" with {braces} but no vars", &v, ATS_NOTIFY_ESCAPE_JSON, out, sizeof(out));
    assert(strcmp(out, "plain \"text\" with {braces} but no vars") == 0);
    printf("ok literal template text untouched\n");
}

static void test_unterminated_token_copied_literally(void)
{
    ats_notify_template_vars_t v = sample_vars();
    char out[64];
    ats_notify_template_render("start {{device_id no closing brace", &v, ATS_NOTIFY_ESCAPE_JSON, out, sizeof(out));
    assert(strcmp(out, "start {{device_id no closing brace") == 0);
    printf("ok unterminated {{ copied literally\n");
}

static void test_truncation_stays_terminated(void)
{
    ats_notify_template_vars_t v = sample_vars();
    char out[8];
    ats_notify_template_render("{{device_id}} extra text that will not fit", &v, ATS_NOTIFY_ESCAPE_JSON, out, sizeof(out));
    assert(strlen(out) < sizeof(out));
    printf("ok truncation stays NUL-terminated (got \"%s\")\n", out);
}

static void test_url_encoding_of_values(void)
{
    /* A zone name with a space and an '&' -- both would otherwise corrupt a
     * URL query string or a form-urlencoded body. */
    ats_notify_template_vars_t v = sample_vars();
    v.zone_name = "Hall & Closet";
    char out[64];
    ats_notify_template_render("https://x.example/hook?zone={{zone_name}}", &v, ATS_NOTIFY_ESCAPE_URL, out, sizeof(out));
    assert(strcmp(out, "https://x.example/hook?zone=Hall%20%26%20Closet") == 0);
    printf("ok URL-encodes substituted values\n");
}

static void test_url_encoding_leaves_unreserved_chars_alone(void)
{
    ats_notify_template_vars_t v = sample_vars();
    char out[64];
    /* device_id ("atsc-a4c1f8") is all unreserved characters -- must come
     * through byte-for-byte, not accidentally percent-encoded. */
    ats_notify_template_render("id={{device_id}}", &v, ATS_NOTIFY_ESCAPE_URL, out, sizeof(out));
    assert(strcmp(out, "id=atsc-a4c1f8") == 0);
    printf("ok URL-encoding leaves unreserved characters untouched\n");
}

static void test_url_encoding_leaves_template_literals_untouched(void)
{
    /* The template's own '?', '&', '=', '/' (URL structure the user wrote)
     * must never be percent-encoded -- only substituted values are. */
    ats_notify_template_vars_t v = sample_vars();
    char out[128];
    ats_notify_template_render("https://x.example/hook?a={{device_id}}&b={{event_name}}", &v,
                                ATS_NOTIFY_ESCAPE_URL, out, sizeof(out));
    assert(strcmp(out, "https://x.example/hook?a=atsc-a4c1f8&b=area-armed") == 0);
    printf("ok URL-encoding leaves the template's own URL structure untouched\n");
}

static void test_url_encoding_of_unicode_style_bytes(void)
{
    /* Any non-unreserved byte (not just spaces) must become %XX -- checked
     * against a quote and a plus sign, two characters with special meaning
     * in a form-urlencoded body specifically. */
    ats_notify_template_vars_t v = sample_vars();
    v.user_name = "O'Brien+Co";
    char out[64];
    ats_notify_template_render("user={{user_name}}", &v, ATS_NOTIFY_ESCAPE_URL, out, sizeof(out));
    assert(strcmp(out, "user=O%27Brien%2BCo") == 0);
    printf("ok URL-encodes non-alphanumeric bytes generally, not just spaces\n");
}

int main(void)
{
    test_basic_substitution();
    test_unknown_var_renders_empty();
    test_json_escaping_of_values();
    test_literal_text_untouched();
    test_unterminated_token_copied_literally();
    test_truncation_stays_terminated();
    test_url_encoding_of_values();
    test_url_encoding_leaves_unreserved_chars_alone();
    test_url_encoding_leaves_template_literals_untouched();
    test_url_encoding_of_unicode_style_bytes();
    printf("all tests passed\n");
    return 0;
}
