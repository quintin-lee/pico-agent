#include "services/ai/coding/coding_types.h"
#include "services/ai/policy/permission.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/tools/registry.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
write_text(const char* path, const char* content)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    fwrite(content, 1, strlen(content), fp);
    fclose(fp);
}

static void
free_msgs(csilk_ai_message_t* msgs, size_t mc)
{
    for (size_t i = 0; i < mc; i++) {
        free((void*)msgs[i].content);
        free((void*)msgs[i].tool_call_id);
        for (size_t j = 0; j < msgs[i].tool_call_count; j++) {
            free(msgs[i].tool_calls[j].id);
            free(msgs[i].tool_calls[j].name);
            free(msgs[i].tool_calls[j].arguments);
        }
        free(msgs[i].tool_calls);
    }
    free(msgs);
}

static void
test_partition_tool_runs(void)
{
    ai_tool_dispatch_run_t runs[16];

    /* Empty */
    assert(ai_loop_partition_tool_runs(NULL, 0, runs) == 0);

    /* All parallel (4) -> 1 parallel run (0, 4) */
    {
        bool elig[4] = {true, true, true, true};
        size_t n = ai_loop_partition_tool_runs(elig, 4, runs);
        assert(n == 1);
        assert(runs[0].start == 0 && runs[0].count == 4 && runs[0].parallel);
    }

    /* >8 parallel (10) -> 1 parallel run (0, 10) */
    {
        bool elig[10];
        for (int i = 0; i < 10; i++) {
            elig[i] = true;
        }
        size_t n = ai_loop_partition_tool_runs(elig, 10, runs);
        assert(n == 1);
        assert(runs[0].start == 0 && runs[0].count == 10 && runs[0].parallel);
    }

    /* Single parallel -> 1 serial run (0, 1) */
    {
        bool elig[1] = {true};
        size_t n = ai_loop_partition_tool_runs(elig, 1, runs);
        assert(n == 1);
        assert(runs[0].start == 0 && runs[0].count == 1 && !runs[0].parallel);
    }

    /* Mixed: [T, T, F, T, T, T, F, T] -> [P(0,2), S(2,1), P(3,3), S(6,1), S(7,1)] */
    {
        bool elig[8] = {true, true, false, true, true, true, false, true};
        size_t n = ai_loop_partition_tool_runs(elig, 8, runs);
        assert(n == 5);
        assert(runs[0].start == 0 && runs[0].count == 2 && runs[0].parallel);
        assert(runs[1].start == 2 && runs[1].count == 1 && !runs[1].parallel);
        assert(runs[2].start == 3 && runs[2].count == 3 && runs[2].parallel);
        assert(runs[3].start == 6 && runs[3].count == 1 && !runs[3].parallel);
        assert(runs[4].start == 7 && runs[4].count == 1 && !runs[4].parallel);
    }

    /* All serial */
    {
        bool elig[2] = {false, false};
        size_t n = ai_loop_partition_tool_runs(elig, 2, runs);
        assert(n == 2);
        assert(runs[0].start == 0 && runs[0].count == 1 && !runs[0].parallel);
        assert(runs[1].start == 1 && runs[1].count == 1 && !runs[1].parallel);
    }

    printf("  [PASS] ai_loop_partition_tool_runs\n");
}

static void
test_retry_after_and_jitter(void)
{
    assert(ai_loop_parse_retry_after_ms("HTTP 429 Too Many Requests; Retry-After: 3") == 3000);
    assert(ai_loop_parse_retry_after_ms("rate limit exceeded, try again in 1.5s") == 1500);
    assert(ai_loop_parse_retry_after_ms("retry after 450ms") == 450);
    assert(ai_loop_parse_retry_after_ms("retry-after: 999") == 60000);
    assert(ai_loop_parse_retry_after_ms("retry-after: 0.01") == 100);
    assert(ai_loop_parse_retry_after_ms("connection reset by peer") == -1);
    assert(ai_loop_parse_retry_after_ms(NULL) == -1);

    /* Ensure default base = 500ms */
    unsetenv("PICO_AGENT_RETRY_BASE_MS");
    long d0 = ai_loop_compute_retry_delay_ms(0, "HTTP 500 Internal Server Error", 0.0);
    long d_mid = ai_loop_compute_retry_delay_ms(0, "HTTP 500 Internal Server Error", 0.5);
    long d1 = ai_loop_compute_retry_delay_ms(0, "HTTP 500 Internal Server Error", 1.0);
    assert(d0 == 400);
    assert(d_mid == 500);
    assert(d1 == 600);

    /* Rate limit doubles base delay */
    long drl = ai_loop_compute_retry_delay_ms(0, "HTTP 429 rate limit exceeded", 0.5);
    assert(drl == 1000);

    /* Retry-After overrides smaller exponential backoff */
    long dra = ai_loop_compute_retry_delay_ms(0, "HTTP 429; Retry-After: 5", 0.5);
    assert(dra == 5000);
    long dra_lo = ai_loop_compute_retry_delay_ms(0, "HTTP 429; Retry-After: 5", 0.0);
    long dra_hi = ai_loop_compute_retry_delay_ms(0, "HTTP 429; Retry-After: 5", 1.0);
    assert(dra_lo == 4000);
    assert(dra_hi == 6000);

    /* Automatic PRNG jitter stays within bounds */
    long d_auto = ai_loop_compute_retry_delay_ms(1, "HTTP 503 overloaded", -1.0);
    assert(d_auto >= 1600 && d_auto <= 2400);

    printf("  [PASS] ai_loop_parse_retry_after_ms & ai_loop_compute_retry_delay_ms\n");
}

static int g_approval_calls = 0;

static int
auto_allow_approval_cb(const ai_approval_request_t* req,
                       ai_approval_decision_t*      out_decision,
                       char*                        out_feedback,
                       size_t                       feedback_cap,
                       void*                        udata)
{
    (void)req;
    (void)udata;
    g_approval_calls++;
    *out_decision = AI_APPROVAL_ALLOW_ONCE;
    if (out_feedback && feedback_cap > 0) {
        out_feedback[0] = '\0';
    }
    return 0;
}

static void
test_mixed_batch_dispatch(void)
{
    char tmpl[] = "/tmp/pico-codex-parity-XXXXXX";
    char* ws = mkdtemp(tmpl);
    assert(ws != NULL);

    char path_a[512], path_b[512];
    snprintf(path_a, sizeof(path_a), "%s/a.txt", ws);
    snprintf(path_b, sizeof(path_b), "%s/b.txt", ws);
    write_text(path_a, "alpha-old\n");
    write_text(path_b, "beta-content\n");

    ai_runtime_context_t ctx;
    ai_runtime_context_init(&ctx);
    ctx.user_id = 1;
    ctx.session_id = 42;
    ctx.enable_coding_tools = true;
    snprintf(ctx.workspace_root, sizeof(ctx.workspace_root), "%s", ws);
    ctx.sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;
    ctx.approval_policy = AI_APPROVAL_NEVER;

    csilk_ai_tool_call_t calls[4] = {
        {.id = (char*)"c1", .name = (char*)"read_file", .arguments = (char*)"{\"path\":\"a.txt\"}"},
        {.id = (char*)"c2", .name = (char*)"read_file", .arguments = (char*)"{\"path\":\"b.txt\"}"},
        {.id = (char*)"c3",
         .name = (char*)"apply_patch",
         .arguments = (char*)"{\"path\":\"a.txt\",\"old_text\":\"alpha-old\",\"new_text\":\"alpha-new\"}"},
        {.id = (char*)"c4", .name = (char*)"read_file", .arguments = (char*)"{\"path\":\"a.txt\"}"},
    };

    csilk_json_t*       tc_record = csilk_json_array();
    uint64_t            seen[LOOP_DUP_CALL_SLOTS];
    size_t              seen_count = 0;
    csilk_ai_message_t* msgs = NULL;
    size_t              mc = 0;

    loop_dispatch_mixed_tools(NULL,
                              &ctx,
                              calls,
                              4,
                              NULL,
                              NULL,
                              NULL,
                              tc_record,
                              seen,
                              &seen_count,
                              &msgs,
                              &mc);

    assert(mc == 4);
    assert(strcmp(msgs[0].tool_call_id, "c1") == 0);
    assert(strstr(msgs[0].content, "alpha-old") != NULL);
    assert(strcmp(msgs[1].tool_call_id, "c2") == 0);
    assert(strstr(msgs[1].content, "beta-content") != NULL);
    assert(strcmp(msgs[2].tool_call_id, "c3") == 0);
    assert(strstr(msgs[2].content, "error") == NULL);
    /* 4th call MUST see updated content and NOT be blocked as duplicate_call */
    assert(strcmp(msgs[3].tool_call_id, "c4") == 0);
    assert(strstr(msgs[3].content, "duplicate_call") == NULL);
    assert(strstr(msgs[3].content, "alpha-new") != NULL);

    free_msgs(msgs, mc);
    csilk_json_free(tc_record);

    /* Mixed batch where coding tool requires approval under AI_APPROVAL_UNTRUSTED
     * routes serially through interactive approver instead of failing with
     * "cannot run in parallel batch". */
    ctx.approval_policy = AI_APPROVAL_UNTRUSTED;
    g_approval_calls = 0;
    ai_runtime_callbacks_t cbs = {0};
    cbs.on_approval_request = auto_allow_approval_cb;

    csilk_ai_tool_call_t ucalls[2] = {
        {.id = (char*)"u1", .name = (char*)"read_file", .arguments = (char*)"{\"path\":\"a.txt\"}"},
        {.id = (char*)"u2", .name = (char*)"read_file", .arguments = (char*)"{\"path\":\"b.txt\"}"},
    };
    tc_record = csilk_json_array();
    seen_count = 0;
    msgs = NULL;
    mc = 0;

    loop_dispatch_mixed_tools(NULL,
                              &ctx,
                              ucalls,
                              2,
                              NULL,
                              &cbs,
                              NULL,
                              tc_record,
                              seen,
                              &seen_count,
                              &msgs,
                              &mc);

    assert(mc == 2);
    assert(strstr(msgs[0].content, "cannot run in parallel batch") == NULL);
    assert(strstr(msgs[1].content, "cannot run in parallel batch") == NULL);
    assert(strstr(msgs[0].content, "alpha-new") != NULL);
    assert(strstr(msgs[1].content, "beta-content") != NULL);

    free_msgs(msgs, mc);
    csilk_json_free(tc_record);
    ai_runtime_context_free(&ctx);

    unlink(path_a);
    unlink(path_b);
    rmdir(ws);

    printf("  [PASS] loop_dispatch_mixed_tools\n");
}

int
main(void)
{
    ai_tool_registry_init();
    ai_permission_set_user_role(1, AI_USER_ROLE_ADMIN);

    printf("Running Codex-parity Phase 1 tests...\n");
    test_partition_tool_runs();
    test_retry_after_and_jitter();
    test_mixed_batch_dispatch();
    printf("ALL CODEX PARITY PHASE 1 TESTS PASSED.\n");
    return 0;
}
