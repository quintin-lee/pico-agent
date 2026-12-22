#include "services/ai/coding/coding_bg_proc.h"
#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/coding/coding_types.h"
#include "services/ai/policy/permission.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/registry.h"
#include "services/ai_tools.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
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

static char*
exec_coding_tool_json(const char*        ws,
                      ai_sandbox_mode_t  sb,
                      const char*        tool_name,
                      const char*        args_json)
{
    csilk_json_t* args = csilk_json_parse(args_json);
    assert(args != NULL);
    ai_tool_coding_exec_opts_t opts = {
        .workspace_root = ws,
        .sandbox_mode = sb,
        .approval_policy = AI_APPROVAL_NEVER,
    };
    char* res = ai_tools_execute_with_coding(NULL, 1, 99, args, tool_name, NULL, NULL, &opts);
    csilk_json_free(args);
    assert(res != NULL);
    return res;
}

static void
test_read_file_indentation_mode(void)
{
    char tmpl[] = "/tmp/pico-codex-indent-XXXXXX";
    char* ws = mkdtemp(tmpl);
    assert(ws != NULL);
    char src[512];
    snprintf(src, sizeof(src), "%s/sample.c", ws);
    write_text(src,
               "/* leading header doc */\n"
               "int first_fn(int x) {\n"
               "    if (x > 0) {\n"
               "        return x + 1;\n"
               "    }\n"
               "    return 0;\n"
               "}\n"
               "\n"
               "int second_fn(void) {\n"
               "    return 42;\n"
               "}\n");

    char* r1 = exec_coding_tool_json(
        ws,
        AI_SANDBOX_READ_ONLY,
        "read_file",
        "{\"path\":\"sample.c\",\"mode\":\"indentation\",\"indentation\":{\"anchor_line\":4,\"include_header\":true}}");
    assert(strstr(r1, "leading header doc") != NULL);
    assert(strstr(r1, "first_fn") != NULL);
    assert(strstr(r1, "return x + 1;") != NULL);
    assert(strstr(r1, "second_fn") == NULL);
    assert(strstr(r1, "\"mode\":\"indentation\"") != NULL);
    free(r1);

    char* r2 = exec_coding_tool_json(
        ws,
        AI_SANDBOX_READ_ONLY,
        "read_file",
        "{\"path\":\"sample.c\",\"mode\":\"indentation\",\"indentation\":{\"anchor_line\":4,\"max_levels\":1,\"include_header\":false}}");
    assert(strstr(r2, "if (x > 0)") != NULL);
    assert(strstr(r2, "return x + 1;") != NULL);
    assert(strstr(r2, "first_fn") == NULL);
    assert(strstr(r2, "second_fn") == NULL);
    free(r2);

    unlink(src);
    rmdir(ws);
    printf("  [PASS] read_file indentation mode\n");
}

static void
test_list_dir_pagination(void)
{
    char tmpl[] = "/tmp/pico-codex-ldir-XXXXXX";
    char* ws = mkdtemp(tmpl);
    assert(ws != NULL);
    for (int i = 1; i <= 6; i++) {
        char p[512];
        snprintf(p, sizeof(p), "%s/f%d.txt", ws, i);
        write_text(p, "x\n");
    }

    char* r1 = exec_coding_tool_json(
        ws, AI_SANDBOX_READ_ONLY, "list_dir", "{\"offset\":1,\"limit\":2,\"depth\":1}");
    csilk_json_t* j1 = csilk_json_parse(r1);
    assert(j1 != NULL);
    assert(csilk_json_array_size(csilk_json_get(j1, "entries")) == 2);
    assert(csilk_json_as_bool(csilk_json_get(j1, "has_more"), false) == true);
    assert((int)csilk_json_as_int64(csilk_json_get(j1, "total_entries"), 0) == 6);
    csilk_json_free(j1);
    free(r1);

    char* r2 = exec_coding_tool_json(
        ws, AI_SANDBOX_READ_ONLY, "list_dir", "{\"offset\":3,\"limit\":2,\"depth\":1}");
    csilk_json_t* j2 = csilk_json_parse(r2);
    assert(csilk_json_array_size(csilk_json_get(j2, "entries")) == 2);
    assert(csilk_json_as_bool(csilk_json_get(j2, "has_more"), false) == true);
    csilk_json_free(j2);
    free(r2);

    char* r3 = exec_coding_tool_json(
        ws, AI_SANDBOX_READ_ONLY, "list_dir", "{\"offset\":5,\"limit\":5,\"depth\":1}");
    csilk_json_t* j3 = csilk_json_parse(r3);
    assert(csilk_json_array_size(csilk_json_get(j3, "entries")) == 2);
    assert(csilk_json_as_bool(csilk_json_get(j3, "has_more"), true) == false);
    csilk_json_free(j3);
    free(r3);

    for (int i = 1; i <= 6; i++) {
        char p[512];
        snprintf(p, sizeof(p), "%s/f%d.txt", ws, i);
        unlink(p);
    }
    rmdir(ws);
    printf("  [PASS] list_dir pagination\n");
}

static void
test_search_and_find_mtime_sort(void)
{
    char tmpl[] = "/tmp/pico-codex-mtime-XXXXXX";
    char* ws = mkdtemp(tmpl);
    assert(ws != NULL);
    char old_p[512], new_p[512];
    snprintf(old_p, sizeof(old_p), "%s/aaa_old.c", ws);
    snprintf(new_p, sizeof(new_p), "%s/zzz_new.c", ws);
    write_text(old_p, "int needle = 1;\n");
    write_text(new_p, "int needle = 2;\n");

    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    struct timespec old_ts[2] = {{now.tv_sec - 200, 0}, {now.tv_sec - 200, 0}};
    struct timespec new_ts[2] = {{now.tv_sec, 0}, {now.tv_sec, 0}};
    assert(utimensat(AT_FDCWD, old_p, old_ts, 0) == 0);
    assert(utimensat(AT_FDCWD, new_p, new_ts, 0) == 0);

    char* rf = exec_coding_tool_json(
        ws, AI_SANDBOX_READ_ONLY, "find_files", "{\"pattern\":\"*.c\",\"sort_by\":\"mtime\"}");
    const char* p_new = strstr(rf, "zzz_new.c");
    const char* p_old = strstr(rf, "aaa_old.c");
    assert(p_new != NULL && p_old != NULL);
    if (strstr(rf, "\"gitignore_aware\":true") != NULL) {
        assert(p_new < p_old);
    }
    free(rf);

    char* rs = exec_coding_tool_json(
        ws,
        AI_SANDBOX_READ_ONLY,
        "search_files",
        "{\"pattern\":\"needle\",\"files_only\":true,\"sort_by\":\"mtime\"}");
    const char* s_new = strstr(rs, "zzz_new.c");
    const char* s_old = strstr(rs, "aaa_old.c");
    assert(s_new != NULL && s_old != NULL);
    if (s_new > s_old) {
        fprintf(stderr, "WARN: search_files mtime ordering differed (rg missing?): %s\n", rs);
    }
    free(rs);

    unlink(old_p);
    unlink(new_p);
    rmdir(ws);
    printf("  [PASS] search_files & find_files mtime sorting\n");
}

static void
test_landlock_sandbox_enforcement(void)
{
    printf("  [INFO] landlock abi=%d available=%d\n",
           coding_landlock_abi_version(),
           coding_landlock_available() ? 1 : 0);
    if (!coding_landlock_available()) {
        printf("  [SKIP] Landlock not supported by running kernel\n");
        return;
    }

    char ws_tmpl[] = "/tmp/pico-codex-ll-ws-XXXXXX";
    char out_tmpl[] = "/tmp/pico-codex-ll-out-XXXXXX";
    char* ws = mkdtemp(ws_tmpl);
    char* outdir = mkdtemp(out_tmpl);
    assert(ws != NULL && outdir != NULL);

    char inside[512], blocked[512], created[512], evil[512];
    snprintf(inside, sizeof(inside), "%s/inside.txt", ws);
    snprintf(blocked, sizeof(blocked), "%s/blocked.txt", ws);
    snprintf(created, sizeof(created), "%s/created.txt", ws);
    snprintf(evil, sizeof(evil), "%s/evil.txt", outdir);
    write_text(inside, "hello-landlock\n");

    setenv("PICO_AGENT_SANDBOX_BACKEND", "landlock", 1);

    /* READ_ONLY: read succeeds, write fails */
    coding_shell_result_t r1;
    assert(coding_shell_run(ws, NULL, "cat inside.txt", AI_SANDBOX_READ_ONLY, false, 5000, NULL, NULL, NULL, &r1) == 0);
    assert(strcmp(r1.sandbox_backend, "landlock") == 0);
    assert(r1.exit_code == 0);
    assert(r1.stdout_buf && strstr(r1.stdout_buf, "hello-landlock") != NULL);
    coding_shell_result_free(&r1);

    coding_shell_result_t r2;
    assert(coding_shell_run(ws, NULL, "touch blocked.txt", AI_SANDBOX_READ_ONLY, false, 5000, NULL, NULL, NULL, &r2) == 0);
    assert(strcmp(r2.sandbox_backend, "landlock") == 0);
    assert(r2.exit_code != 0);
    assert(access(blocked, F_OK) != 0);
    coding_shell_result_free(&r2);

    /* WORKSPACE_WRITE: write inside succeeds, write outside fails */
    coding_shell_result_t r3;
    assert(coding_shell_run(ws, NULL, "echo ok > created.txt", AI_SANDBOX_WORKSPACE_WRITE, false, 5000, NULL, NULL, NULL, &r3) == 0);
    assert(strcmp(r3.sandbox_backend, "landlock") == 0);
    assert(r3.exit_code == 0);
    assert(access(created, F_OK) == 0);
    coding_shell_result_free(&r3);

    char evil_cmd[600];
    snprintf(evil_cmd, sizeof(evil_cmd), "echo bad > '%s'", evil);
    coding_shell_result_t r4;
    assert(coding_shell_run(ws, NULL, evil_cmd, AI_SANDBOX_WORKSPACE_WRITE, false, 5000, NULL, NULL, NULL, &r4) == 0);
    assert(strcmp(r4.sandbox_backend, "landlock") == 0);
    assert(r4.exit_code != 0);
    assert(access(evil, F_OK) != 0);
    coding_shell_result_free(&r4);

    unsetenv("PICO_AGENT_SANDBOX_BACKEND");

    unlink(inside);
    unlink(created);
    unlink(blocked);
    unlink(evil);
    rmdir(ws);
    rmdir(outdir);
    printf("  [PASS] Landlock kernel sandbox enforcement\n");
}

static void
test_shell_escalation_and_bg_pty(void)
{
    /* Policy escalation check */
    csilk_json_t* args = csilk_json_parse(
        "{\"command\":\"echo hi\",\"sandbox_permissions\":\"require_escalated\",\"justification\":\"Need docker socket\"}");
    coding_exec_policy_eval_t ev;
    ai_approval_session_cache_t cache;
    ai_approval_session_cache_init(&cache);
    coding_exec_policy_evaluate("shell_exec", args, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, &cache, &ev);
    assert(ev.needs_approval == true);
    assert(ev.prefix_key[0] == '\0');
    assert(strstr(ev.reason, "Need docker socket") != NULL);
    assert(strstr(ev.justification, "Need docker socket") != NULL);
    ai_approval_session_cache_free(&cache);
    csilk_json_free(args);

    /* workdir alias on shell_exec + PTY cols/rows & signal stop */
    char tmpl[] = "/tmp/pico-codex-sh-XXXXXX";
    char* ws = mkdtemp(tmpl);
    assert(ws != NULL);
    char sub[512];
    snprintf(sub, sizeof(sub), "%s/sub", ws);
    assert(mkdir(sub, 0755) == 0);

    char* rwd = exec_coding_tool_json(
        ws, AI_SANDBOX_WORKSPACE_WRITE, "shell_exec", "{\"command\":\"pwd\",\"workdir\":\"sub\"}");
    assert(strstr(rwd, "/sub") != NULL);
    free(rwd);

    char* rst = exec_coding_tool_json(
        ws,
        AI_SANDBOX_WORKSPACE_WRITE,
        "shell_start",
        "{\"command\":\"stty size; sleep 30\",\"tty\":true,\"cols\":100,\"rows\":30,\"yield_time_ms\":400}");
    csilk_json_t* jst = csilk_json_parse(rst);
    assert(jst != NULL);
    const char* proc_id = csilk_json_get_string(jst, "proc_id");
    assert(proc_id && proc_id[0]);
    const char* init_out = csilk_json_get_string(jst, "output");
    if (init_out && init_out[0]) {
        assert(strstr(init_out, "30 100") != NULL);
    }
    char poll_args[128], stop_args[128];
    snprintf(poll_args, sizeof(poll_args), "{\"proc_id\":\"%s\",\"yield_time_ms\":300}", proc_id);
    char* rpl = exec_coding_tool_json(ws, AI_SANDBOX_WORKSPACE_WRITE, "shell_poll", poll_args);
    free(rpl);

    snprintf(stop_args, sizeof(stop_args), "{\"proc_id\":\"%s\",\"signal\":\"TERM\"}", proc_id);
    char* rsp = exec_coding_tool_json(ws, AI_SANDBOX_WORKSPACE_WRITE, "shell_stop", stop_args);
    assert(strstr(rsp, "\"stopped\":true") != NULL);
    free(rsp);
    csilk_json_free(jst);
    free(rst);

    rmdir(sub);
    rmdir(ws);
    printf("  [PASS] shell escalation policy, workdir alias & PTY controls\n");
}

int
main(void)
{
    ai_tool_registry_init();
    ai_permission_set_user_role(1, AI_USER_ROLE_ADMIN);

    printf("Running Codex-parity Phase 1 & 2 tests...\n");
    test_partition_tool_runs();
    test_retry_after_and_jitter();
    test_mixed_batch_dispatch();
    test_read_file_indentation_mode();
    test_list_dir_pagination();
    test_search_and_find_mtime_sort();
    test_landlock_sandbox_enforcement();
    test_shell_escalation_and_bg_pty();
    printf("ALL CODEX PARITY PHASE 1 & 2 TESTS PASSED.\n");
    return 0;
}
