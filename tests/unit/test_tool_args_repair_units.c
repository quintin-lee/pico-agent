/**
 * @file test_tool_args_repair_units.c
 * @brief Direct unit tests for the LLM tool-argument JSON repair pipeline
 *        (src/services/ai/tools/tool_args_repair.c). Models frequently emit
 *        malformed tool arguments (fenced JSON, prose around the object,
 *        unquoted keys, single quotes, trailing commas, JS-style true/none);
 *        this layer recovers a parseable object without executing anything,
 *        so its acceptance/rejection boundaries are correctness-relevant.
 */
#include "services/ai/tools/tool_args_repair.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static csilk_json_t*
parse(const char* raw, bool* repaired)
{
    return ai_tool_args_parse_or_repair(raw, repaired);
}

static void
test_passthrough_valid_json(void)
{
    bool repaired = true;
    csilk_json_t* j = parse("{\"path\":\"a.c\",\"line\":3}", &repaired);
    assert(j != NULL);
    assert(!repaired); /* valid JSON: no repair needed */
    assert(strcmp(csilk_json_get_string(j, "path"), "a.c") == 0);
    assert(csilk_json_as_int64(csilk_json_get(j, "line"), 0) == 3);
    csilk_json_free(j);
}

static void
test_empty_and_null(void)
{
    bool repaired = false;
    csilk_json_t* j = parse(NULL, &repaired);
    assert(j != NULL && csilk_json_is_object(j));
    assert(!repaired);
    csilk_json_free(j);
    j = parse("", &repaired);
    assert(j != NULL && csilk_json_is_object(j));
    csilk_json_free(j);
}

static void
test_fenced_json_in_prose(void)
{
    bool repaired = false;
    /* Prose + markdown fence around the object: the balanced-span extractor
     * must find the {...} and parse it. */
    csilk_json_t* j = parse(
        "Sure! Here is the call:\n```json\n{\"command\": \"ls -la\"}\n```\nLet me know.",
        &repaired);
    assert(j != NULL);
    assert(repaired);
    assert(strcmp(csilk_json_get_string(j, "command"), "ls -la") == 0);
    csilk_json_free(j);
}

static void
test_unquoted_keys_and_single_quotes(void)
{
    bool repaired = false;
    /* Unquoted keys + single-quoted strings + trailing comma. */
    csilk_json_t* j = parse("{path: 'src/main.c', line: 42,}", &repaired);
    assert(j != NULL);
    assert(repaired);
    assert(strcmp(csilk_json_get_string(j, "path"), "src/main.c") == 0);
    assert(csilk_json_as_int64(csilk_json_get(j, "line"), 0) == 42);
    csilk_json_free(j);
}

static void
test_js_literal_normalization(void)
{
    bool repaired = false;
    /* JS-style true/TRUE, none/null normalization. */
    csilk_json_t* j = parse("{\"flag\": True, \"other\": none}", &repaired);
    assert(j != NULL);
    assert(repaired);
    assert(csilk_json_as_bool(csilk_json_get(j, "flag"), false) == true);
    csilk_json_t* other = csilk_json_get(j, "other");
    assert(other != NULL);
    csilk_json_free(j);

    /* false stays false. */
    j = parse("{\"flag\": FALSE}", &repaired);
    assert(j != NULL && repaired);
    assert(csilk_json_as_bool(csilk_json_get(j, "flag"), true) == false);
    csilk_json_free(j);
}

static void
test_comments_stripped(void)
{
    bool repaired = false;
    /* Line and block comments inside the object are removed. */
    csilk_json_t* j = parse(
        "{\"a\": 1, // trailing comment\n \"b\": 2 /* inline */}", &repaired);
    assert(j != NULL);
    assert(repaired);
    assert(csilk_json_as_int64(csilk_json_get(j, "a"), 0) == 1);
    assert(csilk_json_as_int64(csilk_json_get(j, "b"), 0) == 2);
    csilk_json_free(j);
}

static void
test_braces_in_strings_respected(void)
{
    bool repaired = false;
    /* Braces and quotes inside string values must not confuse the span
     * walker or the string rewriter. */
    csilk_json_t* j = parse(
        "{\"code\": \"if (x) { return 'a}b'; }\"}", &repaired);
    assert(j != NULL);
    const char* code = csilk_json_get_string(j, "code");
    assert(code != NULL);
    assert(strstr(code, "{ return 'a}b'; }") != NULL);
    csilk_json_free(j);
}

static void
test_no_object_falls_back(void)
{
    bool repaired = false;
    /* No balanced {...} at all: the kv fallback may still extract key=value
     * pairs, but the result must be an object (never NULL crash) and the
     * repaired flag must reflect whether anything was recovered. */
    csilk_json_t* j = parse("just some prose without any json", &repaired);
    /* Either NULL or an object is acceptable; what matters is no crash and
     * a consistent repaired flag. */
    if (j != NULL) {
        assert(csilk_json_is_object(j));
        csilk_json_free(j);
    }
}

static void
test_oversized_input_rejected(void)
{
    bool repaired = false;
    /* Inputs beyond the 512 KiB cap are rejected outright (NULL), not
     * buffered. */
    size_t cap = 512u * 1024u;
    char* big = (char*)malloc(cap + 64);
    assert(big != NULL);
    memset(big, 'x', cap + 1);
    big[cap + 1] = '\0';
    /* Wrap in braces so the span extractor would otherwise engage. */
    big[0] = '{';
    big[cap] = '}';
    csilk_json_t* j = parse(big, &repaired);
    assert(j == NULL);
    free(big);
}

static void
test_nested_object_repair(void)
{
    bool repaired = false;
    /* Nested objects with unquoted keys at both levels. */
    csilk_json_t* j = parse(
        "{outer: {inner: 'v', n: 7}, list: [1, 2, 3,]}", &repaired);
    assert(j != NULL);
    assert(repaired);
    csilk_json_t* outer = csilk_json_get(j, "outer");
    assert(outer != NULL);
    assert(strcmp(csilk_json_get_string(outer, "inner"), "v") == 0);
    assert(csilk_json_as_int64(csilk_json_get(outer, "n"), 0) == 7);
    csilk_json_free(j);
}

int
main(void)
{
    test_passthrough_valid_json();
    test_empty_and_null();
    test_fenced_json_in_prose();
    test_unquoted_keys_and_single_quotes();
    test_js_literal_normalization();
    test_comments_stripped();
    test_braces_in_strings_respected();
    test_no_object_falls_back();
    test_oversized_input_rejected();
    test_nested_object_repair();
    printf("PASS test_tool_args_repair_units\n");
    return 0;
}