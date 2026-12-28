/**
 * @file test_ai_runtime_core_units.c
 * @brief Direct unit tests for runtime error/status, fast JSON escaping, limits and context assembly.
 */
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/error.h"
#include "services/ai/runtime/fast_json.h"
#include "services/ai/runtime/limits.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static csilk_json_t*
make_msg(const char* role, const char* content)
{
    csilk_json_t* m = csilk_json_object();
    csilk_json_add_string(m, "role", role);
    csilk_json_add_string(m, "content", content);
    return m;
}

static void
test_error_and_status(void)
{
    assert(strcmp(ai_runtime_error_name(AI_RUNTIME_ERR_OK), "OK") == 0);
    assert(strcmp(ai_runtime_error_name(AI_RUNTIME_ERR_MODEL), "MODEL_ERROR") == 0);
    assert(strcmp(ai_runtime_error_name(AI_RUNTIME_ERR_TOOL), "TOOL_ERROR") == 0);
    assert(strcmp(ai_runtime_error_name(AI_RUNTIME_ERR_POLICY), "POLICY_ERROR") == 0);
    assert(strcmp(ai_runtime_error_name(AI_RUNTIME_ERR_TIMEOUT), "TIMEOUT") == 0);
    assert(strcmp(ai_runtime_error_name(AI_RUNTIME_ERR_CONTEXT_OVERFLOW), "CONTEXT_OVERFLOW") == 0);
    assert(strcmp(ai_runtime_error_name(AI_RUNTIME_ERR_VALIDATION), "VALIDATION_ERROR") == 0);
    assert(strcmp(ai_runtime_error_name(AI_RUNTIME_ERR_CANCELLED), "CANCELLED") == 0);
    assert(strcmp(ai_runtime_error_name((ai_runtime_error_t)9999), "UNKNOWN_ERROR") == 0);

    ai_runtime_status_set(NULL, AI_RUNTIME_ERR_MODEL, "ignored", "ignored");

    ai_runtime_status_t st;
    memset(&st, 'x', sizeof(st));
    ai_runtime_status_set(&st, AI_RUNTIME_ERR_VALIDATION, NULL, NULL);
    assert(st.code == AI_RUNTIME_ERR_VALIDATION);
    assert(st.message[0] == '\0');
    assert(st.detail[0] == '\0');

    char msg[300];
    char detail[600];
    memset(msg, 'm', sizeof(msg) - 1);
    msg[sizeof(msg) - 1] = '\0';
    memset(detail, 'd', sizeof(detail) - 1);
    detail[sizeof(detail) - 1] = '\0';
    ai_runtime_status_set(&st, AI_RUNTIME_ERR_TOOL, msg, detail);
    assert(st.code == AI_RUNTIME_ERR_TOOL);
    assert(strlen(st.message) == 255);
    assert(strlen(st.detail) == 511);
    assert(st.message[255] == '\0');
    assert(st.detail[511] == '\0');
    printf("[PASS] runtime error names and bounded status copy\n");
}

static void
test_fast_json_escape(void)
{
    char dst[128];
    assert(ai_json_escape_fast(NULL, 1, dst, sizeof(dst)) == -1);
    assert(ai_json_escape_fast("a", 1, NULL, sizeof(dst)) == -1);
    assert(ai_json_escape_fast("a", 1, dst, 0) == -1);

    assert(ai_json_escape_fast("", 0, dst, sizeof(dst)) == 0);
    assert(dst[0] == '\0');
    assert(ai_json_escape_fast("hello", 5, dst, sizeof(dst)) == 5);
    assert(strcmp(dst, "hello") == 0);

    const char* raw = "a\"b\\c\n\r\t\b\f\x01";
    const char* expect = "a\\\"b\\\\c\\n\\r\\t\\b\\f\\u0001";
    int n = ai_json_escape_fast(raw, strlen(raw), dst, sizeof(dst));
    assert(n == (int)strlen(expect));
    assert(strcmp(dst, expect) == 0);

    char utf8_dst[16];
    assert(ai_json_escape_fast("\xC3\xA9", 2, utf8_dst, sizeof(utf8_dst)) == 2);
    assert(memcmp(utf8_dst, "\xC3\xA9", 3) == 0);

    char tiny[8];
    assert(ai_json_escape_fast("a", 1, tiny, 2) == 1);
    assert(strcmp(tiny, "a") == 0);
    assert(ai_json_escape_fast("a", 1, tiny, 1) == -1);
    assert(ai_json_escape_fast("\"", 1, tiny, 3) == 2);
    assert(strcmp(tiny, "\\\"") == 0);
    assert(ai_json_escape_fast("\"", 1, tiny, 2) == -1);
    assert(ai_json_escape_fast("\x01", 1, tiny, 7) == 6);
    assert(strcmp(tiny, "\\u0001") == 0);
    assert(ai_json_escape_fast("\x01", 1, tiny, 6) == -1);
    printf("[PASS] fast JSON escape and capacity boundaries\n");
}

static void
test_limits_pre_turn_and_tool_budget(void)
{
    ai_runtime_limits_t lim = ai_runtime_limits_default();
    assert(lim.max_iterations == 10);
    assert(lim.max_segments == 1);
    assert(lim.timeout_ms == 0);
    assert(lim.token_budget == 32768);
    assert(lim.tool_budget == 15);
    assert(lim.cost_budget == 0.0);
    assert(lim.max_history_images == 0);
    assert(lim.max_history_image_mb == 0);

    ai_runtime_stats_t stats = {0};
    ai_runtime_status_t status;
    ai_runtime_limit_stop_t stop = (ai_runtime_limit_stop_t)99;
    assert(ai_runtime_limits_check_pre_turn_ex(NULL, NULL, 0, NULL, 0, &status, &stop));
    assert(stop == AI_RUNTIME_LIMIT_STOP_NONE);

    volatile bool cancel = true;
    assert(!ai_runtime_limits_check_pre_turn_ex(NULL, NULL, 0, &cancel, 0, &status, &stop));
    assert(stop == AI_RUNTIME_LIMIT_STOP_CANCELLED);
    assert(status.code == AI_RUNTIME_ERR_CANCELLED);
    assert(strstr(status.message, "cancelled") != NULL);

    lim.max_iterations = 3;
    assert(!ai_runtime_limits_check_pre_turn_ex(&lim, &stats, 3, NULL, 0, &status, &stop));
    assert(stop == AI_RUNTIME_LIMIT_STOP_MAX_ITERATIONS);
    assert(status.code == AI_RUNTIME_ERR_TIMEOUT);
    assert(strstr(status.detail, "max_iterations limit (3)") != NULL);

    stats.iterations_done = 3;
    assert(!ai_runtime_limits_check_pre_turn(&lim, &stats, NULL, 0, &status));
    stats.iterations_done = 2;

    lim.max_iterations = 10;
    lim.timeout_ms = 500;
    assert(!ai_runtime_limits_check_pre_turn_ex(&lim, &stats, 0, NULL, 500, &status, &stop));
    assert(stop == AI_RUNTIME_LIMIT_STOP_TIMEOUT);
    assert(strstr(status.detail, "Elapsed 500 ms exceeded timeout 500 ms") != NULL);
    lim.timeout_ms = 0;

    lim.token_budget = 100;
    stats.total_tokens = 100;
    assert(!ai_runtime_limits_check_pre_turn_ex(&lim, &stats, 0, NULL, 0, &status, &stop));
    assert(stop == AI_RUNTIME_LIMIT_STOP_TOKEN_BUDGET);
    assert(status.code == AI_RUNTIME_ERR_CONTEXT_OVERFLOW);
    lim.token_budget = 0;

    lim.cost_budget = 1.0;
    stats.total_cost = 1.0;
    assert(!ai_runtime_limits_check_pre_turn_ex(&lim, &stats, 0, NULL, 0, &status, &stop));
    assert(stop == AI_RUNTIME_LIMIT_STOP_COST_BUDGET);
    assert(status.code == AI_RUNTIME_ERR_CONTEXT_OVERFLOW);
    stats.total_cost = 0.5;
    assert(ai_runtime_limits_check_pre_turn_ex(&lim, &stats, 0, NULL, 0, &status, &stop));
    assert(stop == AI_RUNTIME_LIMIT_STOP_NONE);
    assert(status.code == AI_RUNTIME_ERR_OK);
    assert(strcmp(status.message, "OK") == 0);
    assert(status.detail[0] == '\0');

    lim.cost_budget = 0;
    lim.tool_budget = 15;
    stats.tool_calls_count = 10;
    assert(ai_runtime_limits_check_tool_budget(&lim, &stats, 5, &status));
    assert(!ai_runtime_limits_check_tool_budget(&lim, &stats, 6, &status));
    assert(status.code == AI_RUNTIME_ERR_TOOL);
    assert(strstr(status.detail, "10 + 6 would exceed budget 15") != NULL);
    assert(ai_runtime_limits_check_tool_budget(NULL, &stats, 99, &status));
    lim.tool_budget = 0;
    assert(ai_runtime_limits_check_tool_budget(&lim, &stats, 99, &status));
    printf("[PASS] runtime pre-turn and tool budget checks\n");
}

static void
test_limits_token_accounting(void)
{
    ai_runtime_stats_t stats = {0};
    ai_runtime_limits_record_tokens(NULL, 10, 5, 1.0);
    ai_runtime_limits_record_tool_call(NULL, 3);
    ai_runtime_limits_record_tool_call(&stats, 0);
    ai_runtime_limits_record_tool_call(&stats, -1);
    assert(stats.tool_calls_count == 0);

    ai_runtime_limits_record_tokens(&stats, 100, 20, 0.5);
    assert(stats.prompt_tokens == 100);
    assert(stats.last_prompt_tokens == 100);
    assert(stats.cached_tokens == 0);
    assert(stats.last_cached_tokens == 0);
    assert(stats.completion_tokens == 20);
    assert(stats.total_tokens == 120);
    assert(fabs(stats.total_cost - 0.5) < 1e-9);

    ai_runtime_limits_record_tokens_ex(&stats, 50, 80, 0, 7, 0.25);
    assert(stats.prompt_tokens == 150);
    assert(stats.last_prompt_tokens == 50);
    assert(stats.cached_tokens == 50);
    assert(stats.last_cached_tokens == 50);
    assert(stats.reasoning_tokens == 7);
    assert(stats.total_tokens == 170);
    assert(fabs(stats.total_cost - 0.75) < 1e-9);

    ai_runtime_limits_record_subagent_tokens_ex(&stats, 30, 10, 5, 2, 0.125);
    assert(stats.prompt_tokens == 180);
    assert(stats.last_prompt_tokens == 50);
    assert(stats.cached_tokens == 60);
    assert(stats.last_cached_tokens == 50);
    assert(stats.completion_tokens == 25);
    assert(stats.reasoning_tokens == 9);
    assert(stats.total_tokens == 205);
    assert(fabs(stats.total_cost - 0.875) < 1e-9);

    ai_runtime_limits_record_subagent_tokens(&stats, 10, 5, 0.125);
    assert(stats.prompt_tokens == 190);
    assert(stats.last_prompt_tokens == 50);
    assert(stats.completion_tokens == 30);
    assert(stats.total_tokens == 220);

    ai_runtime_limits_record_tool_call(&stats, 2);
    ai_runtime_limits_record_tool_call(&stats, 3);
    assert(stats.tool_calls_count == 5);
    printf("[PASS] token/tool accounting and subagent watermark isolation\n");
}

static void
test_context_init_and_messages(void)
{
    ai_runtime_context_t ctx;
    memset(&ctx, 0xAA, sizeof(ctx));
    ai_runtime_context_init(NULL);
    ai_runtime_context_free(NULL);
    ai_runtime_context_init(&ctx);
    assert(ctx.messages != NULL);
    assert(csilk_json_is_array(ctx.messages));
    assert(csilk_json_array_size(ctx.messages) == 0);
    assert(ctx.metadata != NULL);
    assert(csilk_json_is_object(ctx.metadata));
    assert(ctx.limits.max_iterations == 10);
    assert(fabs(ctx.temperature - 0.7) < 1e-9);
    assert(ctx.sandbox_mode == AI_SANDBOX_WORKSPACE_WRITE);
    assert(ctx.approval_policy == AI_APPROVAL_ON_REQUEST);
    ai_runtime_context_free(&ctx);
    assert(ctx.messages == NULL);
    assert(ctx.metadata == NULL);

    ai_config_t cfg = {0};
    strcpy(cfg.system_prompt, "SYS");
    cfg.context_size = 20;
    csilk_json_t* hist = csilk_json_array();
    csilk_json_array_append(hist, make_msg("system", "stale"));
    csilk_json_array_append(hist, make_msg("user", "hi"));
    csilk_json_array_append(hist, make_msg("assistant", "hello"));
    csilk_json_array_append(hist, make_msg("user", "again"));

    csilk_json_t* out = ai_context_build_messages(&cfg, hist, "now");
    assert(out != NULL);
    assert(csilk_json_is_array(out));
    assert(csilk_json_array_size(out) == 4);
    const csilk_json_t* m0 = csilk_json_array_get(out, 0);
    const csilk_json_t* m1 = csilk_json_array_get(out, 1);
    const csilk_json_t* m2 = csilk_json_array_get(out, 2);
    const csilk_json_t* m3 = csilk_json_array_get(out, 3);
    assert(strcmp(csilk_json_get_string(m0, "role"), "system") == 0);
    assert(strcmp(csilk_json_get_string(m0, "content"), "SYS") == 0);
    assert(strcmp(csilk_json_get_string(m1, "role"), "user") == 0);
    assert(strcmp(csilk_json_get_string(m1, "content"), "hi") == 0);
    assert(strcmp(csilk_json_get_string(m2, "role"), "assistant") == 0);
    assert(strcmp(csilk_json_get_string(m3, "content"), "again\n\nnow") == 0);
    csilk_json_free(out);

    ai_config_t cfg2 = {0};
    cfg2.context_size = 1;
    out = ai_context_build_messages(&cfg2, hist, NULL);
    assert(out != NULL);
    assert(csilk_json_array_size(out) == 2);
    m0 = csilk_json_array_get(out, 0);
    m1 = csilk_json_array_get(out, 1);
    assert(strcmp(csilk_json_get_string(m0, "content"), "You are a professional AI assistant.") == 0);
    assert(strcmp(csilk_json_get_string(m1, "role"), "user") == 0);
    csilk_json_free(out);

    out = ai_context_build_messages(NULL, NULL, "only");
    assert(out != NULL);
    assert(csilk_json_array_size(out) == 2);
    csilk_json_free(out);
    csilk_json_free(hist);
    printf("[PASS] runtime context init/free and message assembly\n");
}

int
main(void)
{
    test_error_and_status();
    test_fast_json_escape();
    test_limits_pre_turn_and_tool_budget();
    test_limits_token_accounting();
    test_context_init_and_messages();
    printf("ALL ai-runtime-core tests PASSED\n");
    return 0;
}
