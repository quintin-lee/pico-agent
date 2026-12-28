/**
 * @file test_ai_memory_distill_units.c
 * @brief Direct unit tests for LLM memory extraction response parsing and sanitization.
 */
#include "services/ai/memory/memory_distill.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
assert_str_field(const csilk_json_t* obj, const char* key, const char* expect)
{
    const char* got = csilk_json_get_string(obj, key);
    assert(got != NULL);
    if (strcmp(got, expect) != 0) {
        fprintf(stderr, "field %s mismatch: got '%s', expect '%s'\n", key, got, expect);
        assert(0);
    }
}

static void
test_parse_valid_fenced_array(void)
{
    const char* raw =
        "Here are extracted memories:\n"
        "```json\n"
        "[\n"
        "  {\"kind\":\"profile\",\"op\":\"update\",\"content\":\"  Works on C\\nprojects  \","
        "\"title\":\"  My   Profile  \",\"memory_key\":\"Profile Key\","
        "\"evidence\":\"  from chat  \",\"expires_at\":\"2025-01\"},\n"
        "  {\"kind\":\"fact\",\"content\":\"Low confidence fact\",\"confidence\":0.4},\n"
        "  {\"kind\":\"bogus\",\"content\":\"Invalid kind\"},\n"
        "  {\"kind\":\"preference\",\"content\":\"Prefers dark mode\",\"title\":\"Theme\","
        "\"evidence\":\"said so\",\"expires_at\":\"2030-01-01\"},\n"
        "  {\"kind\":\"rule\",\"op\":\"conflict\",\"content\":\"Rule `one` [x]\","
        "\"title\":\"Rule One\",\"memory_key\":\"\"},\n"
        "  {\"kind\":\"fact\",\"op\":\"weird\",\"content\":\"Fourth valid item\"}\n"
        "]\n"
        "```\n";

    csilk_json_t* out = ai_memory_distill_parse_response(raw);
    assert(out != NULL && csilk_json_is_array(out));
    assert(csilk_json_array_size(out) == 3);

    const csilk_json_t* item0 = csilk_json_array_get(out, 0);
    assert_str_field(item0, "kind", "profile");
    assert_str_field(item0, "op", "update");
    assert_str_field(item0, "memory_key", "profile_key");
    assert_str_field(item0, "title", "My Profile");
    assert_str_field(item0, "content", "Works on C projects");
    assert_str_field(item0, "evidence", "from chat");
    assert_str_field(item0, "expires_at", "");

    const csilk_json_t* item1 = csilk_json_array_get(out, 1);
    assert_str_field(item1, "kind", "preference");
    assert_str_field(item1, "op", "create");
    assert_str_field(item1, "memory_key", "theme");
    assert_str_field(item1, "title", "Theme");
    assert_str_field(item1, "content", "Prefers dark mode");
    assert_str_field(item1, "evidence", "said so");
    assert_str_field(item1, "expires_at", "2030-01-01");

    const csilk_json_t* item2 = csilk_json_array_get(out, 2);
    assert_str_field(item2, "kind", "rule");
    assert_str_field(item2, "op", "conflict");
    assert_str_field(item2, "memory_key", "rule_one");
    assert_str_field(item2, "title", "Rule One");
    assert_str_field(item2, "content", "Rule 'one' (x)");
    assert_str_field(item2, "evidence", "");
    assert_str_field(item2, "expires_at", "");
    csilk_json_free(out);
    printf("[PASS] distill parse fenced array, filtering, sanitization and 3-item cap\n");
}

static void
test_parse_boundaries(void)
{
    assert(ai_memory_distill_parse_response(NULL) == NULL);
    assert(ai_memory_distill_parse_response("") == NULL);
    assert(ai_memory_distill_parse_response("no brackets here") == NULL);
    assert(ai_memory_distill_parse_response("[]") == NULL);
    assert(ai_memory_distill_parse_response("[1,2,3]") == NULL);
    assert(ai_memory_distill_parse_response("[{\"kind\":\"fact\"}]") == NULL);
    assert(ai_memory_distill_parse_response("[{\"kind\":\"fact\",\"content\":\"   \"}]") == NULL);
    assert(ai_memory_distill_parse_response("```json\n[{bad}]\n```") == NULL);

    csilk_json_t* out =
        ai_memory_distill_parse_response("[{\"kind\":\"fact\",\"content\":\"Half\",\"confidence\":0.5}]");
    assert(out != NULL && csilk_json_array_size(out) == 1);
    csilk_json_free(out);

    out = ai_memory_distill_parse_response(
        "[{\"kind\":\"fact\",\"content\":\"Weird op\",\"op\":\"weird\",\"confidence\":\"unknown\"}]");
    assert(out != NULL && csilk_json_array_size(out) == 1);
    assert_str_field(csilk_json_array_get(out, 0), "op", "create");
    csilk_json_free(out);

    char* huge = (char*)malloc(17010);
    assert(huge != NULL);
    huge[0] = '[';
    memset(huge + 1, ' ', 17000);
    huge[17001] = ']';
    huge[17002] = '\0';
    assert(ai_memory_distill_parse_response(huge) == NULL);
    free(huge);
    printf("[PASS] distill parse NULL/empty/invalid/confidence boundary/oversize\n");
}

int
main(void)
{
    test_parse_valid_fenced_array();
    test_parse_boundaries();
    printf("ALL ai-memory-distill tests PASSED\n");
    return 0;
}
