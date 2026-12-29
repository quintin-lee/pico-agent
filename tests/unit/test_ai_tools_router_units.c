/**
 * @file test_ai_tools_router_units.c
 * @brief Direct unit tests for data-driven tool intent routing and subset selection.
 */
#include "services/ai/tools/tool_router.h"

#include "csilk/csilk.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
test_router_enabled(void)
{
    unsetenv("PICO_AGENT_AI_TOOL_ROUTING");
    assert(ai_tool_router_is_enabled());
    setenv("PICO_AGENT_AI_TOOL_ROUTING", "0", 1);
    assert(!ai_tool_router_is_enabled());
    setenv("PICO_AGENT_AI_TOOL_ROUTING", "OFF", 1);
    assert(!ai_tool_router_is_enabled());
    setenv("PICO_AGENT_AI_TOOL_ROUTING", "False", 1);
    assert(!ai_tool_router_is_enabled());
    setenv("PICO_AGENT_AI_TOOL_ROUTING", "1", 1);
    assert(ai_tool_router_is_enabled());
    setenv("PICO_AGENT_AI_TOOL_ROUTING", "", 1);
    assert(ai_tool_router_is_enabled());
    unsetenv("PICO_AGENT_AI_TOOL_ROUTING");
    printf("[PASS] router enabled env toggles\n");
}

static void
test_classify_and_apply_rules(void)
{
    ai_tool_router_reset_rules();
    assert(ai_tool_router_apply_rules_json(NULL) == -1);
    assert(ai_tool_router_apply_rules_json("") == -1);
    assert(ai_tool_router_apply_rules_json("{") == -1);
    assert(ai_tool_router_apply_rules_json("{}") == -1);
    assert(ai_tool_router_apply_rules_json("{\"replace_defaults\":true}") == -1);
    assert(ai_tool_router_apply_rules_json("{\"replace_defaults\":true,\"rules\":[]}") == 0);
    assert(ai_tool_router_classify_intent("my budget", NULL) == AI_TOOL_GROUP_ALL);
    assert(ai_tool_router_classify_intent(NULL, NULL) == AI_TOOL_GROUP_ALL);

    const char* rules =
        "{\"replace_defaults\":true,\"rules\":["
        "{\"group\":\"calc\",\"keywords\":[\"budget\",\"forecast\"]},"
        "{\"group\":[\"web_news\",\"meta_write\"],\"keywords\":[\"release\"]},"
        "{\"group\":4096,\"keywords\":[\"custom_meta\"]},"
        "{\"group\":\"all\",\"keywords\":[\"everything_custom\"]},"
        "{\"group\":\"invalid\",\"keywords\":[\"x\"]},"
        "{\"group\":\"calc\",\"keywords\":[]}"
        "]}";
    assert(ai_tool_router_apply_rules_json(rules) == 0);
    assert(ai_tool_router_classify_intent("show my budget", NULL) ==
           (AI_TOOL_GROUP_CORE | AI_TOOL_GROUP_CALC));
    assert(ai_tool_router_classify_intent("release notes", NULL) ==
           (AI_TOOL_GROUP_CORE | AI_TOOL_GROUP_WEB_NEWS | AI_TOOL_GROUP_META_WRITE));
    assert(ai_tool_router_classify_intent("hello", "custom_meta context") ==
           (AI_TOOL_GROUP_CORE | 4096u));
    assert(ai_tool_router_classify_intent("everything_custom", NULL) == AI_TOOL_GROUP_ALL);
    assert(ai_tool_router_classify_intent("unrelated request", NULL) == AI_TOOL_GROUP_ALL);
    assert(ai_tool_router_classify_intent("", NULL) == AI_TOOL_GROUP_ALL);

    ai_tool_router_reset_rules();
    const char* merge_rules =
        "{\"replace_defaults\":false,\"rules\":[{\"group\":\"calc\",\"keywords\":[\"budget\"]}]}";
    assert(ai_tool_router_apply_rules_json(merge_rules) == 0);
    assert(ai_tool_router_classify_intent("plan my budget", NULL) ==
           (AI_TOOL_GROUP_CORE | AI_TOOL_GROUP_CALC));
    assert(ai_tool_router_classify_intent("latest news", NULL) ==
           (AI_TOOL_GROUP_CORE | AI_TOOL_GROUP_WEB_NEWS));
    assert(ai_tool_router_classify_intent("comprehensive budget", NULL) == AI_TOOL_GROUP_ALL);
    assert(ai_tool_router_classify_intent("random words", NULL) == AI_TOOL_GROUP_ALL);

    const char* invalid_rule =
        "{\"replace_defaults\":false,\"rules\":[{\"group\":\"calc\",\"keywords\":[\"\"]}]}";
    assert(ai_tool_router_apply_rules_json(invalid_rule) == -1);
    assert(ai_tool_router_classify_intent("plan my budget", NULL) ==
           (AI_TOOL_GROUP_CORE | AI_TOOL_GROUP_CALC));
    ai_tool_router_reset_rules();
    printf("[PASS] router classification, rule injection, validation and fallback\n");
}

static void
test_load_rules_file(void)
{
    ai_tool_router_reset_rules();
    assert(ai_tool_router_load_rules_file("/tmp/pico-test-missing-rules-file.json") == -1);
    assert(ai_tool_router_apply_rules_json(
               "{\"replace_defaults\":true,\"rules\":[{\"group\":\"calc\",\"keywords\":[\"coffee\"]}]}") == 0);
    assert(ai_tool_router_classify_intent("coffee time", NULL) ==
           (AI_TOOL_GROUP_CORE | AI_TOOL_GROUP_CALC));

    char tmpl[] = "/tmp/pico-router-rules-XXXXXX";
    int  fd = mkstemp(tmpl);
    assert(fd >= 0);
    FILE* f = fdopen(fd, "w");
    assert(f != NULL);
    fputs("{\"replace_defaults\":true,\"rules\":[{\"group\":\"web_news\",\"keywords\":[\"weather\"]}]}", f);
    fclose(f);
    assert(ai_tool_router_load_rules_file(tmpl) == 0);
    assert(ai_tool_router_classify_intent("weather tomorrow", NULL) ==
           (AI_TOOL_GROUP_CORE | AI_TOOL_GROUP_WEB_NEWS));
    assert(ai_tool_router_classify_intent("coffee time", NULL) == AI_TOOL_GROUP_ALL);

    f = fopen(tmpl, "w");
    assert(f != NULL);
    fputs("{", f);
    fclose(f);
    assert(ai_tool_router_load_rules_file(tmpl) == -1);
    assert(ai_tool_router_classify_intent("weather tomorrow", NULL) ==
           (AI_TOOL_GROUP_CORE | AI_TOOL_GROUP_WEB_NEWS));

    f = fopen(tmpl, "w");
    assert(f != NULL);
    fclose(f);
    assert(ai_tool_router_load_rules_file(tmpl) == -1);
    unlink(tmpl);
    ai_tool_router_reset_rules();
    printf("[PASS] router rules file load, invalid/empty fallback preservation\n");
}

static void
test_select_subset(void)
{
    csilk_ai_tool_t tools[4];
    memset(tools, 0, sizeof(tools));
    tools[0].type = "function";
    tools[0].function.name = "get_current_time";
    tools[1].type = "function";
    tools[1].function.name = "web_search";
    tools[2].type = "function";
    tools[2].function.name = "mcp:remote";
    tools[3].type = "function";
    tools[3].function.name = "custom_unmapped";

    ai_tool_router_reset_rules();
    assert(ai_tool_router_apply_rules_json(
               "{\"replace_defaults\":true,\"rules\":[{\"group\":4096,\"keywords\":[\"special\"]}]}") == 0);

    size_t out_count = 99;
    csilk_ai_tool_t* subset =
        ai_tool_router_select(tools, 4, "special request", NULL, &out_count);
    assert(subset != NULL && out_count == 3);
    assert(strcmp(subset[0].function.name, "get_current_time") == 0);
    assert(strcmp(subset[1].function.name, "mcp:remote") == 0);
    assert(strcmp(subset[2].function.name, "custom_unmapped") == 0);
    free(subset);

    assert(ai_tool_router_select(tools, 4, "unmatched", NULL, &out_count) == NULL);
    assert(out_count == 0);
    assert(ai_tool_router_select(NULL, 0, "special", NULL, &out_count) == NULL);
    assert(ai_tool_router_select(tools, 4, NULL, NULL, &out_count) == NULL);
    assert(out_count == 0);

    csilk_ai_tool_t all_kept[2] = {tools[0], tools[2]};
    assert(ai_tool_router_select(all_kept, 2, "special", NULL, &out_count) == NULL);
    assert(out_count == 0);

    setenv("PICO_AGENT_AI_TOOL_ROUTING", "0", 1);
    assert(ai_tool_router_select(tools, 4, "special", NULL, &out_count) == NULL);
    unsetenv("PICO_AGENT_AI_TOOL_ROUTING");
    ai_tool_router_reset_rules();
    printf("[PASS] router subset selection, fail-open and disabled bypass\n");
}

int
main(void)
{
    test_router_enabled();
    test_classify_and_apply_rules();
    test_load_rules_file();
    test_select_subset();
    printf("ALL ai-tools-router tests PASSED\n");
    return 0;
}
