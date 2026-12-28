/**
 * @file test_ai_tools_args_repair_units.c
 * @brief Direct unit tests for bounded malformed tool-argument JSON repair.
 */
#include "services/ai/tools/tool_args_repair.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_repair_paths(void)
{
    bool repaired = true;
    csilk_json_t* j = ai_tool_args_parse_or_repair(NULL, &repaired);
    assert(j != NULL && csilk_json_is_object(j));
    assert(csilk_json_object_size(j) == 0);
    assert(!repaired);
    csilk_json_free(j);

    repaired = true;
    j = ai_tool_args_parse_or_repair("", &repaired);
    assert(j != NULL && csilk_json_is_object(j));
    assert(!repaired);
    csilk_json_free(j);

    repaired = true;
    j = ai_tool_args_parse_or_repair("{\"a\":1,\"b\":\"x\"}", &repaired);
    assert(j != NULL && csilk_json_is_object(j));
    assert(!repaired);
    assert(csilk_json_get_int(j, "a") == 1);
    assert(strcmp(csilk_json_get_string(j, "b"), "x") == 0);
    csilk_json_free(j);

    repaired = false;
    j = ai_tool_args_parse_or_repair("Here are args:\n```json\n{\"a\":2}\n```", &repaired);
    assert(j != NULL && repaired);
    assert(csilk_json_get_int(j, "a") == 2);
    csilk_json_free(j);

    repaired = false;
    j = ai_tool_args_parse_or_repair(
        "{ // comment\n a: 'hello',\n /* block */ b: [1, 2,],\n c: None,\n}", &repaired);
    assert(j != NULL && repaired);
    assert(strcmp(csilk_json_get_string(j, "a"), "hello") == 0);
    const csilk_json_t* b = csilk_json_get(j, "b");
    assert(b && csilk_json_is_array(b) && csilk_json_array_size(b) == 2);
    assert(csilk_json_get(j, "c") == NULL || csilk_json_is_null(csilk_json_get(j, "c")));
    csilk_json_free(j);

    repaired = false;
    j = ai_tool_args_parse_or_repair(
        "path = /tmp/file\nnote: 'hello world'\n# ignored\nblank=\n", &repaired);
    assert(j != NULL && repaired);
    assert(strcmp(csilk_json_get_string(j, "path"), "/tmp/file") == 0);
    assert(strcmp(csilk_json_get_string(j, "note"), "hello world") == 0);
    assert(strcmp(csilk_json_get_string(j, "blank"), "") == 0);
    csilk_json_free(j);

    repaired = true;
    assert(ai_tool_args_parse_or_repair("!!! no useful data", &repaired) == NULL);
    assert(!repaired);
    repaired = true;
    assert(ai_tool_args_parse_or_repair("{\"a\": }", &repaired) == NULL);
    assert(!repaired);
    repaired = true;
    assert(ai_tool_args_parse_or_repair("[1,2]", &repaired) == NULL);
    assert(!repaired);
    printf("[PASS] direct/fenced/repair/kv/fallback argument parsing\n");
}

static void
test_repair_bounds(void)
{
    const size_t cap = 512u * 1024u;
    char* huge = (char*)malloc(cap + 2);
    assert(huge != NULL);
    memset(huge, 'x', cap + 1);
    huge[cap + 1] = '\0';
    bool repaired = true;
    assert(ai_tool_args_parse_or_repair(huge, &repaired) == NULL);
    assert(!repaired);
    free(huge);

    /* repaired may be NULL */
    csilk_json_t* j = ai_tool_args_parse_or_repair("{\"k\":1}", NULL);
    assert(j != NULL && csilk_json_get_int(j, "k") == 1);
    csilk_json_free(j);
    j = ai_tool_args_parse_or_repair("k=1", NULL);
    assert(j != NULL && strcmp(csilk_json_get_string(j, "k"), "1") == 0);
    csilk_json_free(j);
    printf("[PASS] repair input-size bound and optional repaired flag\n");
}

int
main(void)
{
    test_repair_paths();
    test_repair_bounds();
    printf("ALL ai-tools-args-repair tests PASSED\n");
    return 0;
}
