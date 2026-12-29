/**
 * @file test_ai_tools_schema_sanitize_units.c
 * @brief Direct unit tests for JSON Schema sanitizer helpers and ref/union/sensitive-property handling.
 */
#include "services/ai/tools/schema_sanitize.h"
#include "services/ai/tools/schema_sanitize_priv.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_util_helpers(void)
{
    assert(ai_schema_ss_is_sensitive_param("Authorization"));
    assert(ai_schema_ss_is_sensitive_param("X-API-Key"));
    assert(ai_schema_ss_is_sensitive_param("api_key"));
    assert(ai_schema_ss_is_sensitive_param("Cookie"));
    assert(ai_schema_ss_is_sensitive_param("sessionId"));
    assert(ai_schema_ss_is_sensitive_param("x-goog-api-key"));
    assert(!ai_schema_ss_is_sensitive_param("name"));
    assert(!ai_schema_ss_is_sensitive_param("x-api-key-2"));
    assert(!ai_schema_ss_is_sensitive_param(NULL));
    assert(!ai_schema_ss_is_sensitive_param("---"));

    const char* null_cases[] = {
        "null",
        "{\"type\":\"null\"}",
        "{\"type\":[\"null\",\"null\"]}",
        "{\"const\":null}",
        "{\"enum\":[null,null]}",
    };
    for (size_t i = 0; i < sizeof(null_cases) / sizeof(null_cases[0]); i++) {
        csilk_json_t* n = csilk_json_parse(null_cases[i]);
        assert(n != NULL);
        assert(ai_schema_ss_branch_is_null(n));
        csilk_json_free(n);
    }
    const char* non_null_cases[] = {"{\"type\":[\"null\",\"string\"]}", "{\"enum\":[null,1]}", "\"null\""};
    for (size_t i = 0; i < sizeof(non_null_cases) / sizeof(non_null_cases[0]); i++) {
        csilk_json_t* n = csilk_json_parse(non_null_cases[i]);
        assert(n != NULL);
        assert(!ai_schema_ss_branch_is_null(n));
        csilk_json_free(n);
    }
    assert(!ai_schema_ss_branch_is_null(NULL));

    csilk_json_t* ext = csilk_json_parse("{\"$ref\":\"https://x/y\",\"description\":\"d\"}");
    csilk_json_t* local = csilk_json_parse("{\"$ref\":\"#/x\"}");
    csilk_json_t* ext_extra = csilk_json_parse("{\"$ref\":\"https://x\",\"type\":\"string\"}");
    assert(ai_schema_ss_branch_is_external_ref_only(ext));
    assert(!ai_schema_ss_branch_is_external_ref_only(local));
    assert(!ai_schema_ss_branch_is_external_ref_only(ext_extra));
    assert(!ai_schema_ss_branch_is_external_ref_only(NULL));
    csilk_json_free(ext);
    csilk_json_free(local);
    csilk_json_free(ext_extra);

    csilk_json_t* root = csilk_json_parse(
        "{\"a\":{\"b\":{\"~key/with~slash\":123}},\"arr\":[{\"x\":\"y\"}]}");
    assert(ai_schema_ss_resolve_ref(root, "#") == root);
    const csilk_json_t* v = ai_schema_ss_resolve_ref(root, "#/a/b/~0key~1with~0slash");
    assert(v && csilk_json_number_value(v) == 123.0);
    v = ai_schema_ss_resolve_ref(root, "#/arr/0/x");
    assert(v && strcmp(csilk_json_string_value(v), "y") == 0);
    assert(ai_schema_ss_resolve_ref(root, "https://x") == NULL);
    assert(ai_schema_ss_resolve_ref(root, "#/missing") == NULL);
    assert(ai_schema_ss_resolve_ref(root, "#foo") == NULL);
    assert(ai_schema_ss_resolve_ref(root, "#/arr/x") == NULL);
    assert(ai_schema_ss_resolve_ref(root, "#/arr/99") == NULL);
    assert(ai_schema_ss_resolve_ref(NULL, "#") == NULL);
    csilk_json_free(root);

    char out[64];
    ai_schema_ss_clean_text("  hello   world\n\t  next  ", 100, out, sizeof(out));
    assert(strcmp(out, "hello world next") == 0);
    ai_schema_ss_clean_text("abcdefghijk", 10, out, sizeof(out));
    assert(strcmp(out, "abcdefg...") == 0);
    ai_schema_ss_clean_text("abcdefghij", 10, out, sizeof(out));
    assert(strcmp(out, "abcdefghij") == 0);
    ai_schema_ss_clean_text(NULL, 10, out, sizeof(out));
    assert(out[0] == '\0');
    ai_schema_ss_clean_text("abc", 10, NULL, 10);
    ai_schema_ss_clean_text("abc", 10, out, 0);
    printf("[PASS] schema sanitize utility helpers (sensitive/null/external/ref/text)\n");
}

static void
test_public_sanitize_fallbacks_and_complex_schema(void)
{
    csilk_json_t* empty = ai_schema_sanitize(NULL);
    assert(empty && csilk_json_is_object(empty) && csilk_json_object_size(empty) == 0);
    csilk_json_free(empty);
    csilk_json_t* arr = csilk_json_parse("[1,2]");
    empty = ai_schema_sanitize(arr);
    assert(empty && csilk_json_object_size(empty) == 0);
    csilk_json_free(empty);
    csilk_json_free(arr);

    empty = ai_schema_sanitize_json(NULL);
    assert(empty && csilk_json_object_size(empty) == 0);
    csilk_json_free(empty);
    empty = ai_schema_sanitize_json("");
    assert(empty && csilk_json_object_size(empty) == 0);
    csilk_json_free(empty);
    empty = ai_schema_sanitize_json("{bad");
    assert(empty && csilk_json_object_size(empty) == 0);
    csilk_json_free(empty);
    empty = ai_schema_sanitize_json("[]");
    assert(empty && csilk_json_object_size(empty) == 0);
    csilk_json_free(empty);
    char* huge = (char*)malloc(256 * 1024 + 2);
    assert(huge != NULL);
    memset(huge, ' ', 256 * 1024 + 1);
    huge[256 * 1024 + 1] = '\0';
    empty = ai_schema_sanitize_json(huge);
    assert(empty && csilk_json_object_size(empty) == 0);
    csilk_json_free(empty);
    free(huge);

    const char* raw =
        "{"
        "\"$schema\":\"http://json-schema.org/draft-07/schema#\","
        "\"$id\":\"urn:x\","
        "\"$defs\":{\"Name\":{\"type\":\"string\",\"description\":\"A  name\"}},"
        "\"type\":[\"null\",\"object\",\"object\"],"
        "\"title\":\"  My   Schema  \","
        "\"description\":\"  Long   description  \","
        "\"properties\":{"
        "  \"Authorization\":{\"type\":\"string\"},"
        "  \"x-api-key\":{\"type\":\"string\"},"
        "  \"cookie\":{\"type\":\"string\"},"
        "  \"name\":{\"$ref\":\"#/$defs/Name\"},"
        "  \"mode\":{\"type\":\"string\"},"
        "  \"choice\":{\"anyOf\":[{\"type\":\"null\"},{\"type\":\"integer\"}]},"
        "  \"multi\":{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"integer\"}]},"
        "  \"count\":{\"type\":[\"null\",\"integer\",\"integer\"]},"
        "  \"nullable_only\":{\"type\":[\"null\"]},"
        "  \"tags\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
        "  \"extra\":{\"type\":\"string\",\"additionalProperties\":true,\"x-custom\":123},"
        "  \"map\":{\"type\":\"object\",\"additionalProperties\":false},"
        "  \"ext\":{\"$ref\":\"https://example.com/x\"}"
        "},"
        "\"required\":[\"name\",\"name\",\"Authorization\",\"mode\"],"
        "\"additionalProperties\":true,"
        "\"x-unknown\":{\"keep\":true}"
        "}";
    csilk_json_t* out = ai_schema_sanitize_json(raw);
    assert(out != NULL && csilk_json_is_object(out));
    assert(csilk_json_get(out, "$schema") == NULL);
    assert(csilk_json_get(out, "$id") == NULL);
    assert(csilk_json_get(out, "$defs") == NULL);
    assert(csilk_json_get(out, "additionalProperties") == NULL);
    assert(strcmp(csilk_json_get_string(out, "type"), "object") == 0);
    assert(strcmp(csilk_json_get_string(out, "title"), "My Schema") == 0);
    assert(strcmp(csilk_json_get_string(out, "description"), "Long description") == 0);
    const csilk_json_t* unk = csilk_json_get(out, "x-unknown");
    assert(unk && csilk_json_bool_value(csilk_json_get(unk, "keep")));
    const csilk_json_t* props = csilk_json_get(out, "properties");
    assert(props && csilk_json_is_object(props));
    assert(csilk_json_get(props, "Authorization") == NULL);
    assert(csilk_json_get(props, "x-api-key") == NULL);
    assert(csilk_json_get(props, "cookie") == NULL);
    const csilk_json_t* name = csilk_json_get(props, "name");
    assert(strcmp(csilk_json_get_string(name, "type"), "string") == 0);
    assert(strcmp(csilk_json_get_string(name, "description"), "A name") == 0);
    const csilk_json_t* choice = csilk_json_get(props, "choice");
    assert(strcmp(csilk_json_get_string(choice, "type"), "integer") == 0);
    const csilk_json_t* multi = csilk_json_get(props, "multi");
    const csilk_json_t* any = csilk_json_get(multi, "anyOf");
    assert(any && csilk_json_is_array(any) && csilk_json_array_size(any) == 2);
    assert(strcmp(csilk_json_get_string(csilk_json_get(props, "count"), "type"), "integer") == 0);
    assert(strcmp(csilk_json_get_string(csilk_json_get(props, "nullable_only"), "type"), "null") == 0);
    const csilk_json_t* tags = csilk_json_get(props, "tags");
    const csilk_json_t* items = csilk_json_get(tags, "items");
    assert(strcmp(csilk_json_get_string(items, "type"), "string") == 0);
    const csilk_json_t* extra = csilk_json_get(props, "extra");
    assert(csilk_json_get(extra, "additionalProperties") == NULL);
    assert(csilk_json_number_value(csilk_json_get(extra, "x-custom")) == 123.0);
    const csilk_json_t* map = csilk_json_get(props, "map");
    assert(csilk_json_bool_value(csilk_json_get(map, "additionalProperties")) == false);
    const csilk_json_t* extp = csilk_json_get(props, "ext");
    assert(csilk_json_get(extp, "$ref") == NULL);
    const csilk_json_t* req = csilk_json_get(out, "required");
    assert(req && csilk_json_array_size(req) == 2);
    assert(strcmp(csilk_json_string_value(csilk_json_array_get(req, 0)), "name") == 0);
    assert(strcmp(csilk_json_string_value(csilk_json_array_get(req, 1)), "mode") == 0);
    csilk_json_free(out);

    const char* allof =
        "{\"allOf\":[{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\"}},"
        "\"required\":[\"a\"]},{\"properties\":{\"b\":{\"type\":\"number\"}},"
        "\"required\":[\"a\",\"b\"]}],\"properties\":{\"c\":{\"type\":\"boolean\"}},"
        "\"required\":[\"c\",\"a\"]}";
    out = ai_schema_sanitize_json(allof);
    assert(strcmp(csilk_json_get_string(out, "type"), "object") == 0);
    props = csilk_json_get(out, "properties");
    assert(csilk_json_object_size(props) == 3);
    assert(csilk_json_get(props, "a") && csilk_json_get(props, "b") && csilk_json_get(props, "c"));
    req = csilk_json_get(out, "required");
    assert(req && csilk_json_array_size(req) == 3);
    csilk_json_free(out);

    const char* cyclic =
        "{\"$defs\":{\"Node\":{\"type\":\"object\",\"properties\":{\"next\":{\"$ref\":\"#/$defs/Node\"}},"
        "\"required\":[\"next\"]}},\"$ref\":\"#/$defs/Node\"}";
    out = ai_schema_sanitize_json(cyclic);
    assert(out && strcmp(csilk_json_get_string(out, "type"), "object") == 0);
    const csilk_json_t* next = csilk_json_get(csilk_json_get(out, "properties"), "next");
    assert(next && csilk_json_is_object(next));
    csilk_json_free(out);
    printf("[PASS] schema sanitize public fallbacks/refs/allOf/unions/sensitive/cycles\n");
}

int
main(void)
{
    test_util_helpers();
    test_public_sanitize_fallbacks_and_complex_schema();
    printf("ALL ai-tools-schema-sanitize tests PASSED\n");
    return 0;
}
