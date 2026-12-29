/**
 * @file test_ai_tools_web_units.c
 * @brief Direct unit tests for web search mode/cache, URL unpacking, HTML parsing and text helpers.
 */
#include "csilk/csilk.h"
#include "services/ai/tools/web_search_internal.h"
#include "services/ai/tools/web_search_tool.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_mode_and_cache(void)
{
    ai_web_search_clear_cache();
    ai_web_search_set_mode(NULL);
    assert(strcmp(ai_web_search_get_mode(), "live") == 0);
    ai_web_search_set_mode("cached");
    assert(strcmp(ai_web_search_get_mode(), "cached") == 0);
    ai_web_search_set_mode("DISABLED");
    assert(strcmp(ai_web_search_get_mode(), "disabled") == 0);
    ai_web_search_set_mode("bogus");
    assert(strcmp(ai_web_search_get_mode(), "disabled") == 0);
    ai_web_search_set_mode("live");
    assert(strcmp(ai_web_search_get_mode(), "live") == 0);

    assert(ai_web_search_cache_put_for_test("query one", 5, "{\"ok\":1}") == 0);
    char* got = ai_web_search_cache_get_for_test("query one", 5);
    assert(got != NULL && strcmp(got, "{\"ok\":1}") == 0);
    free(got);
    assert(ai_web_search_cache_get_for_test("query one", 6) == NULL);
    assert(ai_web_search_cache_get_for_test("query two", 5) == NULL);

    assert(ai_web_search_cache_put_for_test("query one", 5, "{\"ok\":2}") == 0);
    got = ai_web_search_cache_get_for_test("query one", 5);
    assert(got != NULL && strcmp(got, "{\"ok\":2}") == 0);
    free(got);

    ai_web_search_cache_put_for_test("", 5, "{\"ignored\":1}");
    assert(ai_web_search_cache_get_for_test("", 5) == NULL);
    ai_web_search_clear_cache();
    assert(ai_web_search_cache_get_for_test("query one", 5) == NULL);
    ai_web_search_set_mode("live");
    printf("[PASS] web search mode transitions and cache key/overwrite/clear\n");
}

static void
test_url_unpacking(void)
{
    char* u = pico_ws_mf_bing_unpack_url(
        "//www.bing.com/ck/a?u=a1aHR0cHM6Ly9leGFtcGxlLmNvbS9hP2I9MQ==&ntb=1");
    assert(u != NULL && strcmp(u, "https://example.com/a?b=1") == 0);
    free(u);
    u = pico_ws_mf_bing_unpack_url("https://example.com/plain");
    assert(u != NULL && strcmp(u, "https://example.com/plain") == 0);
    free(u);
    u = pico_ws_mf_bing_unpack_url("//www.bing.com/ck/a?u=not_base64!");
    assert(u != NULL && strcmp(u, "//www.bing.com/ck/a?u=not_base64!") == 0);
    free(u);
    u = pico_ws_mf_bing_unpack_url(NULL);
    assert(u != NULL && u[0] == '\0');
    free(u);
    u = pico_ws_mf_bing_unpack_url("");
    assert(u != NULL && u[0] == '\0');
    free(u);

    u = pico_ws_mf_ddg_unpack_url(
        "https://duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.com%2Fa%20b%3Fc%3D1&rut=x");
    assert(u != NULL && strcmp(u, "https://example.com/a b?c=1") == 0);
    free(u);
    u = pico_ws_mf_ddg_unpack_url("//example.com/x");
    assert(u != NULL && strcmp(u, "https://example.com/x") == 0);
    free(u);
    u = pico_ws_mf_ddg_unpack_url("https://example.com/direct");
    assert(u != NULL && strcmp(u, "https://example.com/direct") == 0);
    free(u);
    u = pico_ws_mf_ddg_unpack_url("relative/path");
    assert(u != NULL && strcmp(u, "relative/path") == 0);
    free(u);
    u = pico_ws_mf_ddg_unpack_url(NULL);
    assert(u != NULL && u[0] == '\0');
    free(u);
    printf("[PASS] Bing base64url and DuckDuckGo percent-encoded URL unpacking\n");
}

static void
test_html_parsers(void)
{
    const char* bing =
        "<html><body>"
        "<li class=\"b_algo\"><h2><a href=\"https://example.com/one\">First &amp; One</a></h2>"
        "<div class=\"b_caption\"><p>Plain <b>snippet</b> here</p></div></li>"
        "<li class=\"b_algo\"><h2><a href=\"//www.bing.com/ck/a?u=a1"
        "aHR0cHM6Ly9leGFtcGxlLmNvbS90d28=\">Second</a></h2>"
        "<div class=\"b_caption\"><p>Second snippet</p></div></li>"
        "<li class=\"b_algo\"><h2><a href=\"\">No URL</a></h2></li>"
        "</body></html>";
    csilk_json_t* arr = pico_ws_mf_bing_html_parse(bing, 10);
    assert(arr != NULL && csilk_json_array_size(arr) == 2);
    const csilk_json_t* it = csilk_json_array_get(arr, 0);
    assert(strcmp(csilk_json_get_string(it, "title"), "First & One") == 0);
    assert(strcmp(csilk_json_get_string(it, "url"), "https://example.com/one") == 0);
    assert(strcmp(csilk_json_get_string(it, "snippet"), "Plain snippet here") == 0);
    it = csilk_json_array_get(arr, 1);
    assert(strcmp(csilk_json_get_string(it, "title"), "Second") == 0);
    assert(strcmp(csilk_json_get_string(it, "url"), "https://example.com/two") == 0);
    csilk_json_free(arr);
    arr = pico_ws_mf_bing_html_parse(bing, 1);
    assert(arr != NULL && csilk_json_array_size(arr) == 1);
    csilk_json_free(arr);
    arr = pico_ws_mf_bing_html_parse(bing, 0);
    assert(arr != NULL && csilk_json_array_size(arr) == 0);
    csilk_json_free(arr);
    arr = pico_ws_mf_bing_html_parse(NULL, 5);
    assert(arr != NULL && csilk_json_array_size(arr) == 0);
    csilk_json_free(arr);

    const char* ddg =
        "<div class=\"result\"><a rel=\"nofollow\" class=\"result__a\" "
        "href=\"//duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.com%2Fddg&amp;rut=abc\">"
        "DDG &amp; Result</a><a class=\"result__snippet\" href=\"#\">Snippet <b>text</b></a></div>"
        "<div class=\"result\"><a class=\"result__a\" href=\"https://example.org/direct\">Direct</a>"
        "<div class=\"result__snippet\">Direct snippet</div></div>";
    arr = pico_ws_mf_ddg_html_parse(ddg, 10);
    assert(arr != NULL && csilk_json_array_size(arr) == 2);
    it = csilk_json_array_get(arr, 0);
    assert(strcmp(csilk_json_get_string(it, "title"), "DDG & Result") == 0);
    assert(strcmp(csilk_json_get_string(it, "url"), "https://example.com/ddg") == 0);
    assert(strstr(csilk_json_get_string(it, "snippet"), "Snippet text") != NULL);
    it = csilk_json_array_get(arr, 1);
    assert(strcmp(csilk_json_get_string(it, "title"), "Direct") == 0);
    assert(strcmp(csilk_json_get_string(it, "url"), "https://example.org/direct") == 0);
    assert(strcmp(csilk_json_get_string(it, "snippet"), "Direct snippet") == 0);
    csilk_json_free(arr);
    arr = pico_ws_mf_ddg_html_parse(ddg, 1);
    assert(arr != NULL && csilk_json_array_size(arr) == 1);
    csilk_json_free(arr);
    arr = pico_ws_mf_ddg_html_parse("", 5);
    assert(arr != NULL && csilk_json_array_size(arr) == 0);
    csilk_json_free(arr);
    printf("[PASS] Bing and DuckDuckGo HTML result parsing/capping/skipping\n");
}

static void
test_text_helpers(void)
{
    char ascii[] = "abcdef";
    assert(mf_utf8_truncate(ascii, 3) == 3);
    assert(strcmp(ascii, "abc") == 0);
    char keep[] = "abc";
    assert(mf_utf8_truncate(keep, 5) == 3 && strcmp(keep, "abc") == 0);
    assert(mf_utf8_truncate(NULL, 5) == 0);

    char c1[] = "\xE4\xBD\xA0\xE5\xA5\xBD";
    assert(mf_utf8_truncate(c1, 1) == 0 && c1[0] == '\0');
    char c2[] = "\xE4\xBD\xA0\xE5\xA5\xBD";
    assert(mf_utf8_truncate(c2, 2) == 0 && c2[0] == '\0');
    char c3[] = "\xE4\xBD\xA0\xE5\xA5\xBD";
    assert(mf_utf8_truncate(c3, 3) == 3 && strcmp(c3, "\xE4\xBD\xA0") == 0);
    char c4[] = "\xE4\xBD\xA0\xE5\xA5\xBD";
    assert(mf_utf8_truncate(c4, 4) == 3 && strcmp(c4, "\xE4\xBD\xA0") == 0);

    char* str =
        mf_web_html_unescape_entities("&amp;|&lt;|&gt;|&#39;|&apos;|&quot;|&nbsp;|&#183;|&ensp;|&emsp;|&unknown;");
    assert(str != NULL && strcmp(str, "&|<|>|'|'|\"| |-| | |&unknown;") == 0);
    free(str);
    str = mf_web_html_unescape_entities(NULL);
    assert(str != NULL && str[0] == '\0');
    free(str);

    str = mf_web_html_strip_tags(
        "<html><head><style>.x{color:red}</style></head><body><nav>menu</nav>"
        "<header>head</header><p>Main &amp; <b>more</b></p>"
        "<script>alert(1)</script><footer>foot</footer></body></html>");
    assert(str != NULL);
    assert(strstr(str, "Main & more") != NULL);
    assert(strstr(str, "menu") == NULL);
    assert(strstr(str, "head") == NULL);
    assert(strstr(str, "foot") == NULL);
    assert(strstr(str, "alert") == NULL);
    assert(strstr(str, "color") == NULL);
    assert(strchr(str, '<') == NULL);
    free(str);
    str = mf_web_html_strip_tags("<div>a   b\t c</div>");
    assert(str != NULL && strstr(str, "a b c") != NULL);
    free(str);
    str = mf_web_html_strip_tags(NULL);
    assert(str != NULL && str[0] == '\0');
    free(str);
    printf("[PASS] UTF-8 truncation, entity unescape and HTML tag/block stripping\n");
}

int
main(void)
{
    test_mode_and_cache();
    test_url_unpacking();
    test_html_parsers();
    test_text_helpers();
    printf("ALL ai-tools-web tests PASSED\n");
    return 0;
}
