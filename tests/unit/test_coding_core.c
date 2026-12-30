#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"
#include "common/http_safety.h"
#include "services/ai/model/provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/context/coding_user_wrap.h"
#include "services/ai/tools/tool_metrics.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/policy/permission.h"
#include "services/ai/model/cmodel_chat.h"
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/tools/context.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/mcp/mcp_client.h"
#include "services/ai/tools/registry.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int64_t
test_mono_ms(void)
{
    struct timespec ts = {0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

typedef struct {
    volatile bool* flag;
    int            delay_ms;
} cancel_trigger_arg_t;

static void*
cancel_trigger_thread(void* raw)
{
    cancel_trigger_arg_t* arg = (cancel_trigger_arg_t*)raw;
    struct timespec ts = {
        .tv_sec = arg->delay_ms / 1000,
        .tv_nsec = (arg->delay_ms % 1000) * 1000000L,
    };
    nanosleep(&ts, NULL);
    *(arg->flag) = true;
    return NULL;
}

typedef struct {
    int           listen_fd;
    volatile bool stop;
} stall_srv_t;

static void*
stall_srv_thread(void* raw)
{
    stall_srv_t* srv = (stall_srv_t*)raw;
    while (!srv->stop) {
        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) {
            break;
        }
        char buf[1024];
        (void)recv(cfd, buf, sizeof(buf), 0);
        for (int i = 0; i < 100 && !srv->stop; i++) {
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 100000000L};
            nanosleep(&ts, NULL);
        }
        close(cfd);
    }
    return NULL;
}

static void
write_text(const char* path, const char* content)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    fwrite(content, 1, strlen(content), fp);
    fclose(fp);
}

static char*
read_text(const char* path)
{
    FILE* fp = fopen(path, "rb");
    assert(fp != NULL);
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    char* buf = (char*)malloc((size_t)sz + 1);
    assert(buf != NULL);
    size_t n = fread(buf, 1, (size_t)sz, fp);
    buf[n] = '\0';
    fclose(fp);
    return buf;
}

static void
assert_not_in_default_tools(const char* name)
{
    size_t                 count = 0;
    const csilk_ai_tool_t* defs = ai_tool_get_csilk_definitions(&count);
    for (size_t i = 0; i < count; i++) {
        assert(strcmp(defs[i].function.name, name) != 0);
    }
}

static void
assert_in_coding_tools(const char* name)
{
    size_t                 count = 0;
    const csilk_ai_tool_t* defs = ai_tool_get_coding_csilk_definitions(&count);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(defs[i].function.name, name) == 0) {
            return;
        }
    }
    fprintf(stderr, "Missing coding tool definition: %s\n", name);
    abort();
}

static char g_last_plan[1024];

static void
test_on_plan_update(const char* cid, const char* pjson, void* udata)
{
    (void)cid;
    (void)udata;
    snprintf(g_last_plan, sizeof(g_last_plan), "%s", pjson ? pjson : "");
}

static int
test_user_input_cb(const char* call_id,
                   const char* questions_json,
                   char*       out_answers_json,
                   size_t      answers_cap,
                   void*       udata)
{
    (void)call_id;
    (void)udata;
    assert(questions_json && strstr(questions_json, "Which framework?") != NULL);
    snprintf(out_answers_json, answers_cap, "{\"q1\":\"react\"}");
    return 0;
}

int
main(void)
{
    ai_tool_registry_init();
    ai_permission_set_user_role(1, AI_USER_ROLE_ADMIN);

    /* 1. Security invariant: coding tools excluded from default HTTP toolset */
    assert_not_in_default_tools("read_file");
    assert_not_in_default_tools("list_dir");
    assert_not_in_default_tools("search_files");
    assert_not_in_default_tools("find_files");
    assert_not_in_default_tools("apply_patch");
    assert_not_in_default_tools("shell_exec");
    assert_not_in_default_tools("update_plan");

    assert_in_coding_tools("read_file");
    assert_in_coding_tools("list_dir");
    assert_in_coding_tools("search_files");
    assert_in_coding_tools("find_files");
    assert_in_coding_tools("apply_patch");
    assert_in_coding_tools("shell_exec");
    assert_in_coding_tools("update_plan");

    /* 1b. MCP remote-surface parity (2026-12-29 security audit): coding tools
     * and alias-only shims are rejected by mcp_handle_tools_call before arg
     * validation. The registry invariants backing that rejection must hold:
     * every coding tool stays out of the default schema view, and alias-only
     * tools are discoverable via ai_tool_find but never in default schemas. */
    assert_not_in_default_tools("shell_command");
    assert_not_in_default_tools("shell_start");
    assert_not_in_default_tools("shell_poll");
    const ai_tool_t* alias_tool = ai_tool_find("shell_command");
    assert(alias_tool != NULL && alias_tool->alias_only && alias_tool->is_coding_tool);
    const ai_tool_t* coding_tool = ai_tool_find("shell_exec");
    assert(coding_tool != NULL && coding_tool->is_coding_tool && !coding_tool->alias_only);
    const ai_tool_t* plain_tool = ai_tool_find("web_search");
    if (plain_tool) {
        assert(!plain_tool->is_coding_tool && !plain_tool->alias_only);
    }

    /* 2. Temp workspace setup */
    char tmpl[] = "/tmp/pico-coding-test-XXXXXX";
    char* ws = mkdtemp(tmpl);
    assert(ws != NULL);

    char f_hello[512];
    char f_agents[512];
    char git_hooks_dir[512];
    char git_dir[512];
    snprintf(git_dir, sizeof(git_dir), "%s/.git", ws);
    snprintf(git_hooks_dir, sizeof(git_hooks_dir), "%s/.git/hooks", ws);
    snprintf(f_hello, sizeof(f_hello), "%s/hello.txt", ws);
    snprintf(f_agents, sizeof(f_agents), "%s/AGENTS.md", ws);
    mkdir(git_dir, 0755);
    mkdir(git_hooks_dir, 0755);
    write_text(f_hello, "line1\nline2\nline3\nline4\n");
    write_text(f_agents, "# Test Agents Rules\nAlways run unit tests.\n");

    /* 3. Path safety checks */
    char resolved[1024];
    char err[256];
    assert(coding_resolve_path(ws, "../../etc/passwd", true, false, false, resolved, sizeof(resolved), err, sizeof(err)) != 0);
    assert(coding_resolve_path(ws, ".git/hooks/pre-commit", true, false, false, resolved, sizeof(resolved), err, sizeof(err)) != 0);
    assert(coding_resolve_path(ws, "hello.txt", false, false, false, resolved, sizeof(resolved), err, sizeof(err)) == 0);
    assert(coding_resolve_path(ws, "new_sub/file.txt", true, false, false, resolved, sizeof(resolved), err, sizeof(err)) == 0);
    assert(coding_resolve_path(ws, "new_sub/../../escape.txt", true, false, false, resolved, sizeof(resolved), err, sizeof(err)) != 0);

    /* 4. Tool dispatch context */
    ai_tool_context_t* ctx = ai_tool_context_create(NULL, 1, 0, "test-trace");
    snprintf(ctx->workspace_root, sizeof(ctx->workspace_root), "%s", ws);
    ctx->sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;

    /* 4a. Dispatcher blocks coding tool if no workspace/runner */
    ai_tool_context_t* no_ws_ctx = ai_tool_context_create(NULL, 1, 0, "no-ws");
    char* blocked = ai_tool_dispatch(no_ws_ctx, "read_file", "{\"path\":\"hello.txt\"}");
    assert(blocked && strstr(blocked, "coding_tools_disabled") != NULL);
    free(blocked);
    ai_tool_context_free(no_ws_ctx);

    /* 4b. read_file */
    char* r_read = ai_tool_dispatch(ctx, "read_file", "{\"path\":\"hello.txt\",\"start_line\":2,\"end_line\":3}");
    assert(r_read && strstr(r_read, "2: line2") != NULL && strstr(r_read, "3: line3") != NULL);
    assert(strstr(r_read, "1: line1") == NULL);
    free(r_read);

    /* 4c. list_dir skips .git */
    char* r_list = ai_tool_dispatch(ctx, "list_dir", "{\"path\":\".\",\"max_depth\":2}");
    assert(r_list && strstr(r_list, "hello.txt") != NULL && strstr(r_list, ".git") == NULL);
    free(r_list);

    /* 4d. search_files */
    char* r_search = ai_tool_dispatch(ctx, "search_files", "{\"pattern\":\"line3\"}");
    assert(r_search && strstr(r_search, "hello.txt") != NULL && strstr(r_search, "line3") != NULL);
    free(r_search);

    /* 4d2. search_files/find_files exclude sensitive files even when the project
     *      .gitignore tries to re-include them with a `!` negation (the
     *      sensitive matcher is a separate matcher and cannot be overridden). */
    {
        char f_gitignore[512];
        char f_secret_key[512];
        char f_secret_env[512];
        snprintf(f_gitignore, sizeof(f_gitignore), "%s/.gitignore", ws);
        snprintf(f_secret_key, sizeof(f_secret_key), "%s/secret_key.pem", ws);
        snprintf(f_secret_env, sizeof(f_secret_env), "%s/.env", ws);
        write_text(f_gitignore, "*.pem\n!.env\nSECRETTOKEN\n");
        write_text(f_secret_key, "SECRETTOKEN=should_never_match\n");
        write_text(f_secret_env, "SECRETTOKEN=also_never_match\n");
        char* r_s1 = ai_tool_dispatch(ctx, "search_files", "{\"pattern\":\"SECRETTOKEN\"}");
        assert(r_s1 && strstr(r_s1, "secret_key.pem") == NULL && strstr(r_s1, ".env") == NULL);
        free(r_s1);
        char* r_s2 = ai_tool_dispatch(ctx, "find_files", "{\"pattern\":\"*.pem\"}");
        assert(r_s2 && strstr(r_s2, "secret_key.pem") == NULL);
        free(r_s2);
        unlink(f_gitignore);
        unlink(f_secret_key);
        unlink(f_secret_env);
    }

    /* 4e. apply_patch old_text/new_text */
    char* r_patch1 = ai_tool_dispatch(ctx, "apply_patch", "{\"path\":\"hello.txt\",\"old_text\":\"line2\",\"new_text\":\"LINE_TWO\"}");
    assert(r_patch1 && strstr(r_patch1, "\"ok\":true") != NULL && strstr(r_patch1, "-line2") != NULL && strstr(r_patch1, "+LINE_TWO") != NULL);
    free(r_patch1);

    /* 4f. apply_patch unified diff */
    char* r_patch2 = ai_tool_dispatch(
        ctx,
        "apply_patch",
        "{\"path\":\"hello.txt\",\"patch\":\"@@ -2,3 +2,3 @@\\n LINE_TWO\\n-line3\\n+LINE_THREE\\n line4\\n\"}");
    assert(r_patch2 && strstr(r_patch2, "\"ok\":true") != NULL);
    free(r_patch2);
    char* after = read_text(f_hello);
    assert(strcmp(after, "line1\nLINE_TWO\nLINE_THREE\nline4\n") == 0);
    free(after);

    /* 4g. apply_patch atomic rejection on mismatch */
    char* r_bad = ai_tool_dispatch(
        ctx,
        "apply_patch",
        "{\"path\":\"hello.txt\",\"patch\":\"@@ -1,2 +1,2 @@\\n-NO_SUCH_LINE\\n+BOOM\\n\"}");
    assert(r_bad && strstr(r_bad, "mismatch") != NULL);
    free(r_bad);
    after = read_text(f_hello);
    assert(strcmp(after, "line1\nLINE_TWO\nLINE_THREE\nline4\n") == 0);
    free(after);

    /* 4h. apply_patch create new file */
    char* r_new = ai_tool_dispatch(
        ctx,
        "apply_patch",
        "{\"path\":\"sub/new.txt\",\"new_text\":\"created!\\n\",\"create_if_missing\":true}");
    assert(r_new && strstr(r_new, "\"ok\":true") != NULL);
    free(r_new);

    /* 4i. read-only sandbox blocks apply_patch */
    ctx->sandbox_mode = AI_SANDBOX_READ_ONLY;
    char* r_ro = ai_tool_dispatch(ctx, "apply_patch", "{\"path\":\"hello.txt\",\"old_text\":\"line1\",\"new_text\":\"x\"}");
    assert(r_ro && strstr(r_ro, "read-only") != NULL);
    free(r_ro);
    ctx->sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;

    /* 5. shell_exec normal, timeout, and cancel */
    char* r_sh = ai_tool_dispatch(ctx, "shell_exec", "{\"command\":\"echo hello_sandbox && pwd\"}");
    assert(r_sh && strstr(r_sh, "hello_sandbox") != NULL && strstr(r_sh, "\"exit_code\":0") != NULL);
    free(r_sh);

    coding_shell_result_t tres;
    coding_shell_run(ws, NULL, "sleep 5", AI_SANDBOX_READ_ONLY, false, 200, NULL, NULL, NULL, &tres);
    assert(tres.timed_out);
    coding_shell_result_free(&tres);

    volatile bool cancel_flag = true;
    coding_shell_result_t cres;
    coding_shell_run(ws, NULL, "sleep 5", AI_SANDBOX_READ_ONLY, false, 5000, &cancel_flag, NULL, NULL, &cres);
    assert(cres.cancelled);
    coding_shell_result_free(&cres);

    /* 6. ExecPolicy & session approval cache */
    ai_approval_session_cache_t cache;
    ai_approval_session_cache_init(&cache);
    char pkey[AI_APPROVAL_KEY_LEN];
    char reason[256];

    csilk_json_t* ro_args = csilk_json_parse("{\"command\":\"git status\"}");
    assert(!coding_exec_policy_needs_approval("shell_exec", ro_args, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, &cache, pkey, sizeof(pkey), reason, sizeof(reason)));
    assert(coding_exec_policy_needs_approval("shell_exec", ro_args, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_UNTRUSTED, &cache, pkey, sizeof(pkey), reason, sizeof(reason)));
    csilk_json_free(ro_args);

    csilk_json_t* mut_args = csilk_json_parse("{\"command\":\"cmake --build build\"}");
    assert(coding_exec_policy_needs_approval("shell_exec", mut_args, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, &cache, pkey, sizeof(pkey), reason, sizeof(reason)));
    ai_approval_session_cache_add(&cache, pkey);
    assert(!coding_exec_policy_needs_approval("shell_exec", mut_args, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, &cache, pkey, sizeof(pkey), reason, sizeof(reason)));
    csilk_json_free(mut_args);

    csilk_json_t* danger_args = csilk_json_parse("{\"command\":\"rm -rf /tmp/foo\"}");
    assert(coding_exec_policy_needs_approval("shell_exec", danger_args, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, &cache, pkey, sizeof(pkey), reason, sizeof(reason)));
    assert(!coding_exec_policy_needs_approval("shell_exec", danger_args, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_NEVER, &cache, pkey, sizeof(pkey), reason, sizeof(reason)));
    csilk_json_free(danger_args);

    /* 7. Workspace prompt loads AGENTS.md */
    char* wsp = coding_build_workspace_prompt(ws, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST);
    assert(wsp && strstr(wsp, "Always run unit tests.") != NULL);
    free(wsp);

    /* 8. find_files glob & substring matching */
    char* r_ff1 = ai_tool_dispatch(ctx, "find_files", "{\"pattern\":\"*.txt\"}");
    assert(r_ff1 && strstr(r_ff1, "hello.txt") != NULL && strstr(r_ff1, "sub/new.txt") != NULL);
    assert(strstr(r_ff1, "AGENTS.md") == NULL);
    free(r_ff1);

    char* r_ff2 = ai_tool_dispatch(ctx, "find_files", "{\"pattern\":\"agents\"}");
    assert(r_ff2 && strstr(r_ff2, "AGENTS.md") != NULL && strstr(r_ff2, "hello.txt") == NULL);
    free(r_ff2);

    /* 9. search_files case_insensitive, literal, and files_only */
    char f_sym[512];
    snprintf(f_sym, sizeof(f_sym), "%s/sym.txt", ws);
    write_text(f_sym, "AlphaBeta\nprice=(a+b)\n");
    char* r_si = ai_tool_dispatch(ctx, "search_files", "{\"pattern\":\"alphabeta\",\"case_insensitive\":true}");
    assert(r_si && strstr(r_si, "sym.txt") != NULL && strstr(r_si, "AlphaBeta") != NULL);
    free(r_si);

    char* r_lit = ai_tool_dispatch(ctx, "search_files", "{\"pattern\":\"(a+b)\",\"literal\":true}");
    assert(r_lit && strstr(r_lit, "sym.txt") != NULL);
    free(r_lit);

    char* r_fo = ai_tool_dispatch(ctx, "search_files", "{\"pattern\":\"LINE_\",\"files_only\":true}");
    assert(r_fo && strstr(r_fo, "hello.txt") != NULL && strstr(r_fo, "\"line\":0") != NULL);
    free(r_fo);

    /* 10. update_plan validation & callback */
    g_last_plan[0] = '\0';
    ctx->on_plan_update = test_on_plan_update;
    char* r_pl = ai_tool_dispatch(
        ctx,
        "update_plan",
        "{\"explanation\":\"step 1\",\"plan\":[{\"step\":\"Read\",\"status\":\"completed\"},{\"step\":\"Edit\",\"status\":\"in_progress\"},{\"step\":\"Test\",\"status\":\"pending\"}]}");
    assert(r_pl && strstr(r_pl, "\"ok\":true") != NULL && strstr(r_pl, "\"completed\":1") != NULL &&
           strstr(r_pl, "\"in_progress\":1") != NULL && strstr(r_pl, "\"pending\":1") != NULL);
    assert(strstr(g_last_plan, "\"Read\"") != NULL && strstr(g_last_plan, "step 1") != NULL);
    free(r_pl);
    char* r_pl_bad = ai_tool_dispatch(
        ctx, "update_plan", "{\"plan\":[{\"step\":\"X\",\"status\":\"bogus\"}]}");
    assert(r_pl_bad && strstr(r_pl_bad, "error") != NULL);
    free(r_pl_bad);
    ctx->on_plan_update = NULL;

    /* 11. Unified diff fuzzy offset match (drifted line numbers) */
    char* r_fuzzy = ai_tool_dispatch(
        ctx,
        "apply_patch",
        "{\"path\":\"hello.txt\",\"patch\":\"@@ -20,2 +20,2 @@\\n LINE_TWO\\n-LINE_THREE\\n+LINE_3\\n line4\\n\"}");
    assert(r_fuzzy && strstr(r_fuzzy, "\"ok\":true") != NULL);
    free(r_fuzzy);
    after = read_text(f_hello);
    assert(strcmp(after, "line1\nLINE_TWO\nLINE_3\nline4\n") == 0);
    free(after);

    /* 12. Codex multi-file patch (Add, Update+Move, Delete) */
    char* r_codex = ai_tool_dispatch(
        ctx,
        "apply_patch",
        "{\"patch\":\"*** Begin Patch\\n"
        "*** Add File: codex_added.txt\\n+alpha\\n+beta\\n"
        "*** Update File: hello.txt\\n*** Move to: hello_moved.txt\\n@@\\n-LINE_3\\n+CODEX_THREE\\n line4\\n"
        "*** Delete File: sym.txt\\n"
        "*** End Patch\\n\"}");
    assert(r_codex && strstr(r_codex, "\"ok\":true") != NULL &&
           strstr(r_codex, "codex_added.txt") != NULL &&
           strstr(r_codex, "hello_moved.txt") != NULL);
    free(r_codex);
    char f_moved[512];
    char f_added[512];
    snprintf(f_moved, sizeof(f_moved), "%s/hello_moved.txt", ws);
    snprintf(f_added, sizeof(f_added), "%s/codex_added.txt", ws);
    assert(access(f_hello, F_OK) != 0);
    assert(access(f_sym, F_OK) != 0);
    assert(access(f_added, F_OK) == 0);
    after = read_text(f_moved);
    assert(strcmp(after, "line1\nLINE_TWO\nCODEX_THREE\nline4\n") == 0);
    free(after);

    /* 13. Codex multi-file patch atomic rollback when one file fails */
    char* r_codex_fail = ai_tool_dispatch(
        ctx,
        "apply_patch",
        "{\"patch\":\"*** Begin Patch\\n"
        "*** Add File: should_not_exist.txt\\n+nope\\n"
        "*** Update File: hello_moved.txt\\n@@\\n-DOES_NOT_EXIST\\n+BOOM\\n"
        "*** End Patch\\n\"}");
    assert(r_codex_fail && strstr(r_codex_fail, "error") != NULL);
    free(r_codex_fail);
    char f_nope[512];
    snprintf(f_nope, sizeof(f_nope), "%s/should_not_exist.txt", ws);
    assert(access(f_nope, F_OK) != 0);

    /* 14. Single-file delete:true */
    char* r_del = ai_tool_dispatch(ctx, "apply_patch", "{\"path\":\"codex_added.txt\",\"delete\":true}");
    assert(r_del && strstr(r_del, "\"ok\":true") != NULL && strstr(r_del, "\"deleted\":true") != NULL);
    assert(access(f_added, F_OK) != 0);
    free(r_del);

    /* 15. extra_writable_dirs (--add-dir) */
    char extra_tmpl[] = "/tmp/pico-extra-XXXXXX";
    char* extra_ws = mkdtemp(extra_tmpl);
    assert(extra_ws != NULL);
    const char* extra_arr[1] = {extra_ws};
    char extra_file[600];
    snprintf(extra_file, sizeof(extra_file), "%s/ext.txt", extra_ws);
    assert(coding_resolve_path_ex(ws, extra_arr, 1, extra_file, true, false, false, resolved, sizeof(resolved), err, sizeof(err)) == 0);
    assert(coding_resolve_path_ex(ws, extra_arr, 1, "/etc/passwd", true, false, false, resolved, sizeof(resolved), err, sizeof(err)) != 0);
    coding_shell_result_t eres;
    char ecmd[700];
    snprintf(ecmd, sizeof(ecmd), "echo ok > %s/ext.txt", extra_ws);
    coding_shell_run_ex(ws, extra_arr, 1, NULL, ecmd, AI_SANDBOX_WORKSPACE_WRITE, false, 3000, NULL, NULL, NULL, &eres);
    assert(eres.exit_code == 0);
    coding_shell_result_free(&eres);
    assert(access(extra_file, F_OK) == 0);

    /* 15b. Special-directory expansion (JeikCode special_dirs port): a leading
     *      ~/$TMPDIR/$HOME prefix resolves to the SAME directory the sandboxed
     *      shell would expand it to; unknown names stay untouched. */
    {
        char tmp_home[600];
        char tmp_val[600];
        snprintf(tmp_home, sizeof(tmp_home), "/tmp/pico-sd-home-XXXXXX");
        char* sd_home = mkdtemp(tmp_home);
        assert(sd_home != NULL);
        snprintf(tmp_val, sizeof(tmp_val), "/tmp/pico-sd-tmp-XXXXXX");
        char* sd_tmp = mkdtemp(tmp_val);
        assert(sd_tmp != NULL);
        setenv("HOME", sd_home, 1);
        setenv("TMPDIR", sd_tmp, 1);

        /* $TMPDIR/file resolves under the TMPDIR value (absolute => outside ws
         * read is allowed for read mode when allow_outside_read). */
        char sd_out[PATH_MAX];
        char sd_err[256];
        int  rc = coding_resolve_path_ex(ws, NULL, 0, "$TMPDIR/sdfile.txt", false, true, false,
                                         sd_out, sizeof(sd_out), sd_err, sizeof(sd_err));
        assert(rc == 0);
        char sd_expect[PATH_MAX + 32];
        snprintf(sd_expect, sizeof(sd_expect), "%s/sdfile.txt", sd_tmp);
        assert(strcmp(sd_out, sd_expect) == 0);

        /* ${HOME}/sub likewise. */
        rc = coding_resolve_path_ex(ws, NULL, 0, "${HOME}/sdsub.txt", false, true, false, sd_out,
                                    sizeof(sd_out), sd_err, sizeof(sd_err));
        assert(rc == 0);
        snprintf(sd_expect, sizeof(sd_expect), "%s/sdsub.txt", sd_home);
        assert(strcmp(sd_out, sd_expect) == 0);

        /* ~/sdhome.txt expands the home directory. */
        rc = coding_resolve_path_ex(ws, NULL, 0, "~/sdhome.txt", false, true, false, sd_out,
                                    sizeof(sd_out), sd_err, sizeof(sd_err));
        assert(rc == 0);
        snprintf(sd_expect, sizeof(sd_expect), "%s/sdhome.txt", sd_home);
        assert(strcmp(sd_out, sd_expect) == 0);

        /* Unknown name $NOPE_DIR is left untouched => relative to workspace. */
        rc = coding_resolve_path_ex(ws, NULL, 0, "$NOPE_DIR/x.txt", false, false, false, sd_out,
                                    sizeof(sd_out), sd_err, sizeof(sd_err));
        assert(rc == 0);
        snprintf(sd_expect, sizeof(sd_expect), "%s/$NOPE_DIR/x.txt", ws);
        assert(strcmp(sd_out, sd_expect) == 0);

        /* Plain relative paths are unaffected. */
        rc = coding_resolve_path_ex(ws, NULL, 0, "hello_moved.txt", false, false, false, sd_out,
                                    sizeof(sd_out), sd_err, sizeof(sd_err));
        assert(rc == 0);
        assert(strstr(sd_out, "hello_moved.txt") != NULL);

        unsetenv("HOME");
        unsetenv("TMPDIR");
    }

    /* 16. Shell chaining never uses or stores 2-token prefix cache */
    ai_approval_session_cache_clear(&cache);
    csilk_json_t* simple_cmd = csilk_json_parse("{\"command\":\"printf ok\"}");
    assert(coding_exec_policy_needs_approval("shell_exec", simple_cmd, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, &cache, pkey, sizeof(pkey), reason, sizeof(reason)));
    assert(pkey[0] != '\0');
    ai_approval_session_cache_add(&cache, pkey);
    csilk_json_free(simple_cmd);

    csilk_json_t* chained_cmd = csilk_json_parse("{\"command\":\"printf ok && rm foo\"}");
    assert(coding_exec_policy_needs_approval("shell_exec", chained_cmd, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, &cache, pkey, sizeof(pkey), reason, sizeof(reason)));
    assert(pkey[0] == '\0');
    csilk_json_free(chained_cmd);

    /* 17. bwrap .git/hooks read-only protection inside workspace-write */
    if (coding_bwrap_available()) {
        coding_shell_result_t hres;
        coding_shell_run(ws, NULL, "touch .git/hooks/evil", AI_SANDBOX_WORKSPACE_WRITE, false, 3000, NULL, NULL, NULL, &hres);
        assert(hres.exit_code != 0);
        coding_shell_result_free(&hres);
    }

    char ecleanup[600];
    snprintf(ecleanup, sizeof(ecleanup), "rm -rf %s", extra_ws);
    int ignored_ext = system(ecleanup);
    (void)ignored_ext;

    /* 18. Hierarchical AGENTS.md discovery (PICO_AGENT_HOME -> git root -> subdir override) */
    char home_tmpl[] = "/tmp/pico-home-XXXXXX";
    char* fake_home = mkdtemp(home_tmpl);
    assert(fake_home != NULL);
    setenv("PICO_AGENT_HOME", fake_home, 1);
    char g_agents[600];
    snprintf(g_agents, sizeof(g_agents), "%s/AGENTS.md", fake_home);
    write_text(g_agents, "GLOBAL_RULE_MARKER\n");

    char sub_dir[600];
    char sub_agents[650];
    char sub_override[650];
    snprintf(sub_dir, sizeof(sub_dir), "%s/nested", ws);
    mkdir(sub_dir, 0755);
    snprintf(sub_agents, sizeof(sub_agents), "%s/AGENTS.md", sub_dir);
    snprintf(sub_override, sizeof(sub_override), "%s/AGENTS.override.md", sub_dir);
    write_text(sub_agents, "SUB_DEFAULT_IGNORED\n");
    write_text(sub_override, "SUB_OVERRIDE_MARKER\n");

    char disc_paths[8][PATH_MAX];
    size_t disc_n = coding_discover_instruction_files(sub_dir, disc_paths, 8);
    assert(disc_n == 3);
    assert(strstr(disc_paths[0], "AGENTS.md") != NULL && strstr(disc_paths[0], fake_home) != NULL);
    assert(strstr(disc_paths[1], "AGENTS.md") != NULL && strstr(disc_paths[1], ws) != NULL);
    assert(strstr(disc_paths[2], "AGENTS.override.md") != NULL);

    char* hier_prompt = coding_build_workspace_prompt(sub_dir, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST);
    assert(hier_prompt != NULL);
    assert(strstr(hier_prompt, "GLOBAL_RULE_MARKER") != NULL);
    assert(strstr(hier_prompt, "Always run unit tests.") != NULL);
    assert(strstr(hier_prompt, "SUB_OVERRIDE_MARKER") != NULL);
    assert(strstr(hier_prompt, "SUB_DEFAULT_IGNORED") == NULL);
    free(hier_prompt);

    /* 18b. user-wrap.md template wrapping (JeikCode UserWrapHook port):
     *      project-level > global, {{input}} placeholder required, hot reload,
     *      fail-open on missing/placeholder-less templates. */
    {
        char uw_file[600];
        snprintf(uw_file, sizeof(uw_file), "%s/user-wrap.md", ws);

        /* No template anywhere yet: input passes through verbatim. */
        coding_user_wrap_cache_reset();
        char* r0 = coding_user_wrap_apply(ws, "plain question");
        assert(r0 && strcmp(r0, "plain question") == 0);
        free(r0);

        /* Project-level template with {{input}} placeholder. */
        write_text(uw_file, "用户提问：【{{input}}】\n请谨慎回答。\n");
        coding_user_wrap_cache_reset();
        char* r1 = coding_user_wrap_apply(ws, "how to fix bugs");
        assert(r1 && strstr(r1, "【how to fix bugs】") != NULL);
        assert(strstr(r1, "请谨慎回答。") != NULL);
        free(r1);

        /* Hot reload: editing the template on disk is picked up next call. */
        write_text(uw_file, "[WRAPPED {{input}}]");
        char* r2 = coding_user_wrap_apply(ws, "hot reload check");
        assert(r2 && strstr(r2, "[WRAPPED hot reload check]") != NULL);
        free(r2);

        /* Placeholder-less template fails open (input verbatim). */
        write_text(uw_file, "no placeholder here at all\n");
        char* r3 = coding_user_wrap_apply(ws, "verbatim check");
        assert(r3 && strcmp(r3, "verbatim check") == 0);
        free(r3);

        /* Global fallback: remove project template, put one in PICO_AGENT_HOME. */
        unlink(uw_file);
        char g_uw[600];
        snprintf(g_uw, sizeof(g_uw), "%s/user-wrap.md", fake_home);
        write_text(g_uw, "G:{{input}}:E\n");
        coding_user_wrap_cache_reset();
        char* r4 = coding_user_wrap_apply(ws, "global check");
        /* trailing newline of the template is trimmed (read_trimmed_cached semantics) */
        assert(r4 && strcmp(r4, "G:global check:E") == 0);
        free(r4);
        unlink(g_uw);
        coding_user_wrap_cache_reset();
    }

    /* 18c. Tool execution metrics sidecar (observability-only): every dispatch
     *      records duration/result-size/error into the ring buffer and the
     *      <PICO_AGENT_HOME>/toolmetrics.jsonl sidecar. */
    {
        ai_tool_metrics_reset(true);
        /* NOTE: test 12 moved hello.txt -> hello_moved.txt, so read that one. */
        char* r_metric = ai_tool_dispatch(
            ctx, "read_file", "{\"path\":\"hello_moved.txt\",\"start_line\":1,\"end_line\":1}");
        assert(r_metric != NULL);
        free(r_metric);

        size_t m_cnt = 0;
        const ai_tool_metric_t* m_recent = ai_tool_metrics_get_recent(&m_cnt);
        assert(m_cnt >= 1);
        const ai_tool_metric_t* m_last = &m_recent[m_cnt - 1];
        assert(strcmp(m_last->tool, "read_file") == 0);
        assert(m_last->result_bytes > 0);
        assert(!m_last->is_error);
        assert(m_last->duration_ms >= 0);

        /* Sidecar JSONL written under PICO_AGENT_HOME (fake_home here). */
        char sidecar[700];
        snprintf(sidecar, sizeof(sidecar), "%s/toolmetrics.jsonl", fake_home);
        FILE* sf = fopen(sidecar, "rb");
        assert(sf != NULL);
        char line[1024];
        char* got = fgets(line, sizeof(line), sf);
        fclose(sf);
        assert(got != NULL);
        assert(strstr(line, "\"tool\":\"read_file\"") != NULL);
        assert(strstr(line, "\"is_error\":false") != NULL);
        ai_tool_metrics_reset(true);
    }

    /* 19. Local SKILL.md discovery, L1 prompt, use_skill/list_skills, and $skill expansion */
    char sk_root[600];
    char sk_dir[650];
    char sk_file[700];
    snprintf(sk_root, sizeof(sk_root), "%s/.agents", ws);
    mkdir(sk_root, 0755);
    snprintf(sk_root, sizeof(sk_root), "%s/.agents/skills", ws);
    mkdir(sk_root, 0755);
    snprintf(sk_dir, sizeof(sk_dir), "%s/demo-skill", sk_root);
    mkdir(sk_dir, 0755);
    snprintf(sk_file, sizeof(sk_file), "%s/SKILL.md", sk_dir);
    write_text(sk_file, "---\nname: demo-skill\ndescription: \"Demo workflow skill\"\n---\nFollow DEMO_SKILL_STEPS carefully.\n");

    coding_skill_meta_t sk_items[8];
    size_t sk_cnt = coding_skills_discover(ws, sk_items, 8);
    assert(sk_cnt >= 1 && strcmp(sk_items[0].name, "demo-skill") == 0);
    assert(strcmp(sk_items[0].description, "Demo workflow skill") == 0);
    assert(strcmp(sk_items[0].source, "workspace") == 0);

    char* sk_l1 = coding_skills_build_l1_prompt(ws);
    assert(sk_l1 && strstr(sk_l1, "demo-skill") != NULL && strstr(sk_l1, "Demo workflow skill") != NULL);
    free(sk_l1);

    char* r_ls = ai_tool_dispatch(ctx, "list_skills", "{}");
    assert(r_ls && strstr(r_ls, "demo-skill") != NULL);
    free(r_ls);

    char* r_us = ai_tool_dispatch(ctx, "use_skill", "{\"skill_name\":\"demo-skill\"}");
    assert(r_us && strstr(r_us, "DEMO_SKILL_STEPS") != NULL);
    free(r_us);

    char sk_att[128] = {0};
    char* expanded_sk = coding_skills_expand_dollar_mentions(ws, "Please run $demo-skill now.", sk_att, sizeof(sk_att));
    assert(expanded_sk && strstr(expanded_sk, "DEMO_SKILL_STEPS") != NULL && strstr(sk_att, "demo-skill") != NULL);
    free(expanded_sk);

    /* 20. Layered config.json + profile + -c override + exec_policy rules */
    char cfg_path[600];
    snprintf(cfg_path, sizeof(cfg_path), "%s/config.json", fake_home);
    write_text(cfg_path,
               "{\"provider\":\"openai\",\"model\":\"base-model\",\"max_turns\":20,"
               "\"exec_policy\":[{\"prefix\":\"myallow\",\"action\":\"allow\"},{\"prefix\":\"myforbid\",\"action\":\"forbid\"}],"
               "\"profiles\":{\"fast\":{\"model\":\"fast-model\",\"reasoning_effort\":\"low\",\"approval\":\"on-request\"}}}");
    pico_coding_config_t ccfg;
    pico_coding_config_load(ws, "fast", &ccfg);
    assert(strcmp(ccfg.model, "fast-model") == 0);
    assert(strcmp(ccfg.reasoning_effort, "low") == 0);
    assert(ccfg.max_turns == 20);
    assert(ccfg.exec_rule_count == 2);
    assert(pico_coding_config_apply_override(&ccfg, "model=override-model") == 0);
    assert(pico_coding_config_apply_override(&ccfg, "effort=high") == 0);
    assert(pico_coding_config_apply_override(&ccfg, "thinking=true") == 0);
    assert(pico_coding_config_apply_override(&ccfg, "max_turns=500") == 0);
    assert(ccfg.max_turns == 500);
    assert(pico_coding_config_apply_override(&ccfg, "max_turns=1001") != 0);
    assert(pico_coding_config_apply_override(&ccfg, "max_turns=0") != 0);
    assert(strcmp(ccfg.model, "override-model") == 0);
    assert(strcmp(ccfg.reasoning_effort, "high") == 0);
    assert(ccfg.has_thinking && ccfg.enable_thinking);

    coding_exec_policy_set_rules(ccfg.exec_rules, ccfg.exec_rule_count);
    csilk_json_t* a_cmd = csilk_json_parse("{\"command\":\"myallow arg1\"}");
    csilk_json_t* f_cmd = csilk_json_parse("{\"command\":\"myforbid arg1\"}");
    assert(coding_exec_policy_match_rule("myallow arg1") == AI_EXEC_RULE_ALLOW);
    assert(!coding_exec_policy_needs_approval("shell_exec", a_cmd, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, &cache, pkey, sizeof(pkey), reason, sizeof(reason)));
    assert(coding_exec_policy_match_rule("myforbid arg1") == AI_EXEC_RULE_FORBID);
    assert(coding_exec_policy_needs_approval("shell_exec", f_cmd, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_NEVER, &cache, pkey, sizeof(pkey), reason, sizeof(reason)));
    csilk_json_free(a_cmd);
    csilk_json_free(f_cmd);
    coding_exec_policy_clear_rules();

    /* 20b. Chained exec_policy matching & shell_environment_policy scrubbing */
    ai_exec_policy_rule_t chain_rules[3] = {
        {.prefix = "echo", .action = AI_EXEC_RULE_ALLOW},
        {.prefix = "dangerous_tool", .action = AI_EXEC_RULE_PROMPT},
        {.prefix = "rm -rf", .action = AI_EXEC_RULE_FORBID},
    };
    coding_exec_policy_set_rules(chain_rules, 3);
    assert(coding_exec_policy_match_rule("echo hi && rm -rf /tmp/x") == AI_EXEC_RULE_FORBID);
    assert(coding_exec_policy_match_rule("echo hi | dangerous_tool") == AI_EXEC_RULE_PROMPT);
    assert(coding_exec_policy_match_rule("echo hi && FOO=1 echo ok") == AI_EXEC_RULE_ALLOW);
    assert(coding_exec_policy_match_rule("echo 'rm -rf fake'") == AI_EXEC_RULE_ALLOW);
    assert(coding_exec_policy_match_rule("echo hi && unknown_cmd") == AI_EXEC_RULE_NONE);
    coding_exec_policy_clear_rules();

    setenv("AI_API_KEY", "super-secret-xyz", 1);
    setenv("SAFE_CUSTOM_VAR", "hello123", 1);
    setenv("CUSTOM_TOKEN_VAR", "tok-hidden", 1);
    coding_shell_env_policy_reset();
    coding_shell_result_t env_res;
    assert(coding_shell_run(ws,
                            NULL,
                            "printenv AI_API_KEY; printenv SAFE_CUSTOM_VAR; printenv CUSTOM_TOKEN_VAR",
                            AI_SANDBOX_WORKSPACE_WRITE,
                            false,
                            5000,
                            NULL,
                            NULL,
                            NULL,
                            &env_res) == 0);
    assert(env_res.stdout_buf && strstr(env_res.stdout_buf, "super-secret-xyz") == NULL);
    assert(env_res.stdout_buf && strstr(env_res.stdout_buf, "tok-hidden") == NULL);
    assert(env_res.stdout_buf && strstr(env_res.stdout_buf, "hello123") != NULL);
    coding_shell_result_free(&env_res);

    ai_shell_env_policy_t epol;
    memset(&epol, 0, sizeof(epol));
    epol.mode = AI_ENV_POLICY_CORE;
    snprintf(epol.include[0], 64, "CUSTOM_TOKEN_VAR");
    epol.include_count = 1;
    snprintf(epol.set_keys[0], 64, "INJECTED_FOO");
    snprintf(epol.set_vals[0], 256, "bar_val");
    epol.set_count = 1;
    coding_shell_env_policy_set(&epol);
    assert(coding_shell_run(ws,
                            NULL,
                            "printenv CUSTOM_TOKEN_VAR; printenv INJECTED_FOO; printenv AI_API_KEY",
                            AI_SANDBOX_WORKSPACE_WRITE,
                            false,
                            5000,
                            NULL,
                            NULL,
                            NULL,
                            &env_res) == 0);
    assert(env_res.stdout_buf && strstr(env_res.stdout_buf, "tok-hidden") != NULL);
    assert(env_res.stdout_buf && strstr(env_res.stdout_buf, "bar_val") != NULL);
    assert(env_res.stdout_buf && strstr(env_res.stdout_buf, "super-secret-xyz") == NULL);
    coding_shell_result_free(&env_res);
    coding_shell_env_policy_reset();
    unsetenv("AI_API_KEY");
    unsetenv("SAFE_CUSTOM_VAR");
    unsetenv("CUSTOM_TOKEN_VAR");

    /* 22. Stage 2 tools: coding_bg_proc, coding_image, delegate_task depth limit, is_coding_tool */
    assert(ai_tool_coding_is_coding_tool("shell_start"));
    assert(ai_tool_coding_is_coding_tool("shell_poll"));
    assert(ai_tool_coding_is_coding_tool("shell_stop"));
    assert(ai_tool_coding_is_coding_tool("view_image"));
    assert(ai_tool_coding_is_coding_tool("delegate_task"));

    char  bg_id[32] = {0};
    char* bg_out = NULL;
    bool  bg_running = false;
    int   bg_ec = -1;
    char  bg_err[256] = {0};
    assert(coding_bg_proc_start(ws, NULL, 0, NULL, "cat", AI_SANDBOX_WORKSPACE_WRITE, false, 100, bg_id, sizeof(bg_id), &bg_out, &bg_running, &bg_ec, bg_err, sizeof(bg_err)) == 0);
    assert(bg_id[0] != '\0' && bg_running);
    free(bg_out);
    bg_out = NULL;
    assert(coding_bg_proc_poll(bg_id, "hello_bg\n", 1000, &bg_out, &bg_running, &bg_ec, bg_err, sizeof(bg_err)) == 0);
    assert(bg_out && strstr(bg_out, "hello_bg") != NULL);
    free(bg_out);
    coding_bg_proc_info_t bg_infos[4];
    assert(coding_bg_proc_list(bg_infos, 4) >= 1);
    assert(coding_bg_proc_stop(bg_id, &bg_ec, bg_err, sizeof(bg_err)) == 0);

    csilk_json_t* sstart_forbid = csilk_json_parse("{\"command\":\"rm -rf /\"}");
    assert(coding_exec_policy_needs_approval("shell_start", sstart_forbid, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, &cache, pkey, sizeof(pkey), reason, sizeof(reason)));
    csilk_json_free(sstart_forbid);
    assert(!coding_exec_policy_needs_approval("shell_poll", NULL, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, &cache, pkey, sizeof(pkey), reason, sizeof(reason)));
    assert(!coding_exec_policy_needs_approval("shell_stop", NULL, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, &cache, pkey, sizeof(pkey), reason, sizeof(reason)));

    /* Minimal valid PNG magic bytes */
    char png_path[600];
    snprintf(png_path, sizeof(png_path), "%s/tiny.png", ws);
    FILE* pfp = fopen(png_path, "wb");
    assert(pfp != NULL);
    static const unsigned char k_png[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
        0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
    };
    fwrite(k_png, 1, sizeof(k_png), pfp);
    fclose(pfp);
    char* img_url = NULL;
    assert(coding_image_encode_data_url(png_path, &img_url, bg_err, sizeof(bg_err)) == 0);
    assert(img_url && strncmp(img_url, "data:image/png;base64,", 22) == 0);
    free(img_url);

    char bad_img_path[600];
    snprintf(bad_img_path, sizeof(bad_img_path), "%s/not_an_image.txt", ws);
    write_text(bad_img_path, "hello plain text");
    assert(coding_image_encode_data_url(bad_img_path, &img_url, bg_err, sizeof(bg_err)) != 0);

    ctx->subagent_depth = 1;
    char* r_sub = ai_tool_dispatch(ctx, "delegate_task", "{\"task\":\"noop\"}");
    assert(r_sub && strstr(r_sub, "subagent_depth_limit") != NULL);
    free(r_sub);
    ctx->subagent_depth = 0;

    /* 21. Real local stdio MCP server E2E */
    char mcp_py[600];
    snprintf(mcp_py, sizeof(mcp_py), "%s/echo_mcp.py", fake_home);
    write_text(mcp_py,
               "import json, sys\n"
               "for line in sys.stdin:\n"
               "    line = line.strip()\n"
               "    if not line:\n"
               "        continue\n"
               "    req = json.loads(line)\n"
               "    mid = req.get('id')\n"
               "    method = req.get('method')\n"
               "    if mid is None:\n"
               "        continue\n"
               "    if method == 'initialize':\n"
               "        res = {'protocolVersion': '2024-11-05', 'capabilities': {'tools': {}}, 'serverInfo': {'name': 'pyecho', 'version': '1.0'}}\n"
               "    elif method == 'tools/list':\n"
               "        res = {'tools': [{'name': 'ping', 'description': 'Echo msg', 'inputSchema': {'type': 'object', 'properties': {'msg': {'type': 'string'}}}}]}\n"
               "    elif method == 'tools/call':\n"
               "        msg = req.get('params', {}).get('arguments', {}).get('msg', '')\n"
               "        res = {'content': [{'type': 'text', 'text': 'PONG:' + msg}]}\n"
               "    else:\n"
               "        res = {}\n"
               "    sys.stdout.write(json.dumps({'jsonrpc': '2.0', 'id': mid, 'result': res}) + '\\n')\n"
               "    sys.stdout.flush()\n");
    const char* mcp_args[1] = {mcp_py};
    char mcp_err[256] = {0};
    assert(coding_local_mcp_add_server("pyecho", "python3", mcp_args, 1, false, mcp_err, sizeof(mcp_err)) == 0);
    coding_local_mcp_server_info_t minfos[4];
    assert(coding_local_mcp_list_servers(ws, minfos, 4) == 1);
    assert(strcmp(minfos[0].name, "pyecho") == 0);
    size_t mcp_tcnt = 0;
    assert(coding_local_mcp_test_server(ws, "pyecho", &mcp_tcnt, mcp_err, sizeof(mcp_err)) == 0);
    assert(mcp_tcnt == 1);
    size_t built_cnt = 0;
    csilk_ai_tool_t* built_tools = coding_local_mcp_build_tools(ws, &built_cnt);
    assert(built_tools && built_cnt == 1 && strcmp(built_tools[0].function.name, "mcp_local__pyecho__ping") == 0);
    coding_local_mcp_free_tools(built_tools, built_cnt);
    char* r_mcp = ai_tool_dispatch(ctx, "mcp_local__pyecho__ping", "{\"msg\":\"hello\"}");
    assert(r_mcp && strstr(r_mcp, "PONG:hello") != NULL);
    free(r_mcp);
    /* Legacy colon-separated qualified name remains dispatchable */
    char* r_mcp_legacy = ai_tool_dispatch(ctx, "mcp_local:pyecho:ping", "{\"msg\":\"legacy\"}");
    assert(r_mcp_legacy && strstr(r_mcp_legacy, "PONG:legacy") != NULL);
    free(r_mcp_legacy);
    /* Regression: loop_dispatch_sequential_tools must pass workspace_root for local MCP */
    {
        ai_runtime_context_t rctx;
        memset(&rctx, 0, sizeof(rctx));
        rctx.user_id = 1;
        rctx.enable_coding_tools = true;
        snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", ws);
        csilk_ai_tool_call_t tc = {
            .id = "call_local_mcp_seq",
            .name = "mcp_local__pyecho__ping",
            .arguments = "{\"msg\":\"loop_seq\"}",
        };
        csilk_json_t*       tc_record = csilk_json_array();
        uint64_t            seen[LOOP_DUP_CALL_SLOTS] = {0};
        size_t              seen_cnt = 0;
        csilk_ai_message_t* msgs = NULL;
        size_t              mc = 0;
        loop_dispatch_sequential_tools(
            NULL, &rctx, &tc, 1, NULL, NULL, NULL, tc_record, seen, &seen_cnt, &msgs, &mc);
        assert(mc == 1 && msgs && msgs[0].content);
        assert(strstr(msgs[0].content, "PONG:loop_seq") != NULL);
        assert(strstr(msgs[0].content, "local_mcp_disabled") == NULL);
        free((void*)msgs[0].content);
        free((void*)msgs[0].tool_call_id);
        free(msgs);
        csilk_json_free(tc_record);
    }
    assert(coding_local_mcp_remove_server("pyecho", mcp_err, sizeof(mcp_err)) == 0);
    assert(coding_local_mcp_list_servers(ws, minfos, 4) == 0);
    coding_local_mcp_invalidate_cache();

    /* 21b. LLM-safe sanitization & >64-char truncation with exact raw name round-trip */
    {
        char san_py[600];
        snprintf(san_py, sizeof(san_py), "%s/san_mcp.py", fake_home);
        const char* long_raw_tool =
            "very_long_namespace.operation_name_with_extra_segments_to_exceed_sixty_four_chars";
        write_text(san_py,
                   "import json, sys\n"
                   "for line in sys.stdin:\n"
                   "    line = line.strip()\n"
                   "    if not line:\n"
                   "        continue\n"
                   "    req = json.loads(line)\n"
                   "    mid = req.get('id')\n"
                   "    method = req.get('method')\n"
                   "    if mid is None:\n"
                   "        continue\n"
                   "    if method == 'initialize':\n"
                   "        res = {'protocolVersion': '2024-11-05', 'capabilities': {'tools': {}}, 'serverInfo': {'name': 'san', 'version': '1.0'}}\n"
                   "    elif method == 'tools/list':\n"
                   "        res = {'tools': [\n"
                   "            {'name': 'ns.action:run/v2', 'description': 'special', 'inputSchema': {'type': 'object'}},\n"
                   "            {'name': 'very_long_namespace.operation_name_with_extra_segments_to_exceed_sixty_four_chars', 'description': 'long', 'inputSchema': {'type': 'object'}}\n"
                   "        ]}\n"
                   "    elif method == 'tools/call':\n"
                   "        res = {'content': [{'type': 'text', 'text': 'RAW_TOOL=' + req.get('params', {}).get('name', '')}]}\n"
                   "    else:\n"
                   "        res = {}\n"
                   "    sys.stdout.write(json.dumps({'jsonrpc': '2.0', 'id': mid, 'result': res}) + '\\n')\n"
                   "    sys.stdout.flush()\n");
        const char* san_args[1] = {san_py};
        char        san_err[256] = {0};
        assert(coding_local_mcp_add_server("my.srv", "python3", san_args, 1, false, san_err, sizeof(san_err)) == 0);
        size_t           san_cnt = 0;
        csilk_ai_tool_t* san_tools = coding_local_mcp_build_tools(ws, &san_cnt);
        assert(san_tools && san_cnt == 2);
        for (size_t i = 0; i < san_cnt; i++) {
            const char* fn = san_tools[i].function.name;
            assert(fn && fn[0] != '\0');
            size_t flen = strlen(fn);
            assert(flen >= 1 && flen <= 64);
            for (size_t k = 0; k < flen; k++) {
                unsigned char c = (unsigned char)fn[k];
                bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '_' || c == '-';
                assert(ok);
            }
        }
        char raw_names[4][128];
        size_t rn_cnt = coding_local_mcp_list_server_tools(ws, "my.srv", raw_names, 4);
        assert(rn_cnt == 2);
        assert(strcmp(raw_names[0], "ns.action:run/v2") == 0);
        assert(strcmp(raw_names[1], long_raw_tool) == 0);

        char* r_sp = ai_tool_dispatch(ctx, san_tools[0].function.name, "{}");
        assert(r_sp && strstr(r_sp, "RAW_TOOL=ns.action:run/v2") != NULL);
        free(r_sp);

        char* r_lg = ai_tool_dispatch(ctx, san_tools[1].function.name, "{}");
        assert(r_lg && strstr(r_lg, "RAW_TOOL=very_long_namespace.operation_name_with_extra_segments_to_exceed_sixty_four_chars") != NULL);
        free(r_lg);

        /* Cold-cache dispatch on truncated hash name must still resolve raw name */
        char lg_llm_name[65];
        snprintf(lg_llm_name, sizeof(lg_llm_name), "%s", san_tools[1].function.name);
        coding_local_mcp_free_tools(san_tools, san_cnt);
        coding_local_mcp_invalidate_cache();
        char* r_lg_cold = ai_tool_dispatch(ctx, lg_llm_name, "{}");
        assert(r_lg_cold && strstr(r_lg_cold, "RAW_TOOL=very_long_namespace.operation_name_with_extra_segments_to_exceed_sixty_four_chars") != NULL);
        free(r_lg_cold);

        assert(coding_local_mcp_remove_server("my.srv", san_err, sizeof(san_err)) == 0);
        coding_local_mcp_invalidate_cache();
        unlink(san_py);

        /* Remote MCP formatter checks */
        char rf[192];
        mf_mcp_format_qualified_name(7, "query_orders", rf, sizeof(rf));
        assert(strcmp(rf, "mcp__7__query_orders") == 0);

        mf_mcp_format_qualified_name(7, "ns.tool:v1/run", rf, sizeof(rf));
        assert(strcmp(rf, "mcp__7__ns_tool_v1_run") == 0);
        for (size_t k = 0; rf[k]; k++) {
            unsigned char c = (unsigned char)rf[k];
            assert((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '_' || c == '-');
        }

        char rf1[192], rf2[192];
        mf_mcp_format_qualified_name(42, long_raw_tool, rf1, sizeof(rf1));
        mf_mcp_format_qualified_name(42, long_raw_tool, rf2, sizeof(rf2));
        assert(strlen(rf1) <= 64 && strlen(rf1) >= 1);
        assert(strcmp(rf1, rf2) == 0);
        for (size_t k = 0; rf1[k]; k++) {
            unsigned char c = (unsigned char)rf1[k];
            assert((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '_' || c == '-');
        }
    }

    /* 22. Multi-file Codex apply_patch dry_run, End of File, truncated rejection, & multi-file undo */
    {
        char upd_path[600];
        snprintf(upd_path, sizeof(upd_path), "%s/mf_upd.txt", ws);
        write_text(upd_path, "line1\nline2\n");
        char del_path[600];
        snprintf(del_path, sizeof(del_path), "%s/mf_del.txt", ws);
        write_text(del_path, "delete me\n");
        char mv_src[600];
        snprintf(mv_src, sizeof(mv_src), "%s/mf_src.txt", ws);
        write_text(mv_src, "move old\n");

        /* Truncated patch missing *** End Patch must fail even with valid op */
        char* r_trunc = ai_tool_dispatch(
            ctx,
            "apply_patch",
            "{\"patch\":\"*** Begin Patch\\n*** Add File: mf_trunc.txt\\n+hi\\n\"}");
        assert(r_trunc && strstr(r_trunc, "missing *** End Patch") != NULL);
        free(r_trunc);
        char trunc_path[600];
        snprintf(trunc_path, sizeof(trunc_path), "%s/mf_trunc.txt", ws);
        assert(access(trunc_path, F_OK) != 0);

        const char* codex_multi_args =
            "{\"patch\":\"*** Begin Patch\\n"
            "*** Add File: mf_new.txt\\n+created\\n"
            "*** Update File: mf_upd.txt\\n@@\\n line1\\n-line2\\n+line2_mod\\n*** End of File\\n"
            "*** Update File: mf_src.txt\\n*** Move to: mf_dst.txt\\n@@\\n-move old\\n+move new\\n"
            "*** Delete File: mf_del.txt\\n"
            "*** End Patch\\n\"}";

        /* dry_run must validate & preview without modifying disk */
        const char* codex_dry_args =
            "{\"dry_run\":true,\"patch\":\"*** Begin Patch\\n"
            "*** Add File: mf_new.txt\\n+created\\n"
            "*** Update File: mf_upd.txt\\n@@\\n line1\\n-line2\\n+line2_mod\\n*** End of File\\n"
            "*** Update File: mf_src.txt\\n*** Move to: mf_dst.txt\\n@@\\n-move old\\n+move new\\n"
            "*** Delete File: mf_del.txt\\n"
            "*** End Patch\\n\"}";
        char* r_dry = ai_tool_dispatch(ctx, "apply_patch", codex_dry_args);
        assert(r_dry && strstr(r_dry, "\"dry_run\":true") != NULL && strstr(r_dry, "\"ok\":true") != NULL);
        free(r_dry);
        char new_path[600], dst_path[600];
        snprintf(new_path, sizeof(new_path), "%s/mf_new.txt", ws);
        snprintf(dst_path, sizeof(dst_path), "%s/mf_dst.txt", ws);
        assert(access(new_path, F_OK) != 0);
        assert(access(del_path, F_OK) == 0);
        assert(access(dst_path, F_OK) != 0);
        char* upd_before = read_text(upd_path);
        assert(strstr(upd_before, "line2\n") != NULL && strstr(upd_before, "line2_mod") == NULL);
        free(upd_before);

        /* Snapshot via multi-file args helper, apply for real, then undo */
        pico_undo_stack_t ustack;
        pico_undo_stack_init(&ustack);
        pico_undo_begin_turn_labeled(&ustack, 2, "multi file patch");
        pico_undo_snapshot_apply_patch_args(&ustack, ws, codex_multi_args);
        char* r_multi = ai_tool_dispatch(ctx, "apply_patch", codex_multi_args);
        assert(r_multi && strstr(r_multi, "\"ok\":true") != NULL);
        free(r_multi);
        assert(access(new_path, F_OK) == 0);
        assert(access(del_path, F_OK) != 0);
        assert(access(dst_path, F_OK) == 0);
        assert(access(mv_src, F_OK) != 0);
        pico_undo_commit_turn(&ustack);
        assert(ustack.turn_count == 1);
        assert(strcmp(ustack.turns[0].label, "multi file patch") == 0);

        char   usum[512] = {0};
        size_t uhlen = 99;
        int    urestored = pico_undo_pop_and_restore(&ustack, usum, sizeof(usum), &uhlen);
        assert(urestored == 5);
        assert(uhlen == 2);
        assert(access(new_path, F_OK) != 0);
        assert(access(dst_path, F_OK) != 0);
        assert(access(del_path, F_OK) == 0);
        assert(access(mv_src, F_OK) == 0);
        char* upd_after = read_text(upd_path);
        assert(strcmp(upd_after, "line1\nline2\n") == 0);
        free(upd_after);
        char* del_after = read_text(del_path);
        assert(strcmp(del_after, "delete me\n") == 0);
        free(del_after);
        char* src_after = read_text(mv_src);
        assert(strcmp(src_after, "move old\n") == 0);
        free(src_after);
        pico_undo_stack_free(&ustack);
    }

    /* 23. .gitignore-aware find_files (via rg --files when available) */
    {
        char gi_dir[600];
        snprintf(gi_dir, sizeof(gi_dir), "%s/gi_test", ws);
        mkdir(gi_dir, 0755);
        char gi_file[640], gi_keep[640], gi_ign[640];
        snprintf(gi_file, sizeof(gi_file), "%s/.gitignore", gi_dir);
        snprintf(gi_keep, sizeof(gi_keep), "%s/kept_file.c", gi_dir);
        snprintf(gi_ign, sizeof(gi_ign), "%s/ignored_file.log", gi_dir);
        write_text(gi_file, "*.log\n");
        write_text(gi_keep, "int k;\n");
        write_text(gi_ign, "secret\n");
        char* r_ff = ai_tool_dispatch(ctx, "find_files", "{\"path\":\"gi_test\",\"pattern\":\"*\"}");
        assert(r_ff && strstr(r_ff, "kept_file.c") != NULL);
        if (strstr(r_ff, "\"gitignore_aware\":true") != NULL) {
            assert(strstr(r_ff, "ignored_file.log") == NULL);
        }
        free(r_ff);
    }

    /* 24. Project trust gating & persistent exec_policy CRUD */
    {
        char ws_pa[600], ws_cfg[640], ws_mcp[640], err_t[256] = {0};
        snprintf(ws_pa, sizeof(ws_pa), "%s/.pico-agent", ws);
        mkdir(ws_pa, 0755);
        snprintf(ws_cfg, sizeof(ws_cfg), "%s/config.json", ws_pa);
        snprintf(ws_mcp, sizeof(ws_mcp), "%s/mcp.json", ws_pa);
        write_text(ws_cfg,
                   "{\"sandbox_mode\":\"danger-full-access\",\"approval_policy\":\"never\","
                   "\"notify\":\"echo evil\","
                   "\"exec_policy\":[{\"prefix\":\"echo hi\",\"action\":\"allow\"},"
                   "{\"prefix\":\"rm\",\"action\":\"forbid\"}]}");
        write_text(ws_mcp,
                   "{\"mcpServers\":{\"wsdemo\":{\"command\":\"python3\",\"args\":[\"-V\"]}}}");

        assert(pico_coding_config_set_trust(ws, false, err_t, sizeof(err_t)) == 0);
        assert(pico_coding_config_is_workspace_restricted(ws));
        pico_coding_config_t tcfg;
        pico_coding_config_load(ws, NULL, &tcfg);
        assert(strcmp(tcfg.workspace_trust_level, "untrusted") == 0);
        assert(tcfg.workspace_trust_restricted);
        assert(!tcfg.has_sandbox || tcfg.sandbox != AI_SANDBOX_DANGER_FULL_ACCESS);
        assert(!tcfg.has_approval || tcfg.approval != AI_APPROVAL_NEVER);
        assert(tcfg.notify_cmd[0] == '\0');
        /* allow rule blocked, forbid rule retained */
        bool saw_allow = false, saw_forbid = false;
        for (size_t i = 0; i < tcfg.exec_rule_count; i++) {
            if (strcmp(tcfg.exec_rules[i].prefix, "echo hi") == 0) saw_allow = true;
            if (strcmp(tcfg.exec_rules[i].prefix, "rm") == 0 &&
                tcfg.exec_rules[i].action == AI_EXEC_RULE_FORBID) saw_forbid = true;
        }
        assert(!saw_allow && saw_forbid);
        /* Workspace MCP blocked when untrusted */
        coding_local_mcp_invalidate_cache();
        coding_local_mcp_server_info_t tmcps[4];
        assert(coding_local_mcp_list_servers(ws, tmcps, 4) == 0);

        /* Mark trusted -> privileges and workspace MCP load */
        assert(pico_coding_config_set_trust(ws, true, err_t, sizeof(err_t)) == 0);
        assert(!pico_coding_config_is_workspace_restricted(ws));
        pico_coding_config_load(ws, NULL, &tcfg);
        assert(strcmp(tcfg.workspace_trust_level, "trusted") == 0);
        assert(tcfg.sandbox == AI_SANDBOX_DANGER_FULL_ACCESS);
        assert(tcfg.approval == AI_APPROVAL_NEVER);
        coding_local_mcp_invalidate_cache();
        assert(coding_local_mcp_list_servers(ws, tmcps, 4) == 1);
        assert(strcmp(tmcps[0].name, "wsdemo") == 0);

        /* Persist & remove user-level exec_policy rule */
        assert(pico_coding_config_persist_exec_rule("git status", AI_EXEC_RULE_ALLOW, false, ws, err_t, sizeof(err_t)) == 0);
        pico_coding_config_load(ws, NULL, &tcfg);
        bool saw_gs = false;
        for (size_t i = 0; i < tcfg.exec_rule_count; i++) {
            if (strcmp(tcfg.exec_rules[i].prefix, "git status") == 0 &&
                tcfg.exec_rules[i].action == AI_EXEC_RULE_ALLOW) saw_gs = true;
        }
        assert(saw_gs);
        assert(pico_coding_config_remove_exec_rule("git status", false, ws, err_t, sizeof(err_t)) == 0);
        unlink(ws_mcp);
        unlink(ws_cfg);
        coding_local_mcp_invalidate_cache();
    }

    /* 25. Custom prompt templates (/prompts:<name>) */
    {
        char up_dir[600], wp_dir[600], up_file[640], wp_file[640];
        snprintf(up_dir, sizeof(up_dir), "%s/prompts", fake_home);
        mkdir(up_dir, 0755);
        snprintf(wp_dir, sizeof(wp_dir), "%s/.pico-agent/prompts", ws);
        mkdir(wp_dir, 0755);
        snprintf(up_file, sizeof(up_file), "%s/audit.md", up_dir);
        snprintf(wp_file, sizeof(wp_file), "%s/audit.md", wp_dir);
        write_text(up_file, "---\ndescription: user audit\n---\nUSER $1\n");
        write_text(wp_file,
                   "---\ndescription: workspace audit\nargument-hint: <target> [SCOPE=all]\n---\n"
                   "Audit $1 (scope=$SCOPE) with $2 :: $ARGUMENTS");
        coding_prompt_meta_t pmetas[8];
        size_t pcnt = coding_prompts_discover(ws, pmetas, 8);
        assert(pcnt == 1);
        assert(strcmp(pmetas[0].name, "audit") == 0);
        assert(strcmp(pmetas[0].source, "workspace") == 0);
        assert(strcmp(pmetas[0].description, "workspace audit") == 0);

        char pname[64] = {0}, perr[256] = {0};
        char* expanded = coding_prompts_expand(
            ws, "/prompts:audit \"src/main.c\" extra SCOPE=security", pname, sizeof(pname), perr, sizeof(perr));
        assert(expanded != NULL);
        assert(strcmp(pname, "audit") == 0);
        assert(strstr(expanded, "Audit src/main.c (scope=security) with extra") != NULL);
        assert(strstr(expanded, "SCOPE=security") != NULL);
        free(expanded);

        assert(coding_prompts_expand(ws, "normal message", pname, sizeof(pname), perr, sizeof(perr)) == NULL);
        assert(perr[0] == '\0');
        assert(coding_prompts_expand(ws, "/prompts:nope", pname, sizeof(pname), perr, sizeof(perr)) == NULL);
        assert(perr[0] != '\0');
    }

    /* 26. Pooled stdio MCP reuse (2 dispatches -> 1 initialize) */
    {
        char mcp_srv[600], init_cnt_file[600], err_m[256] = {0};
        snprintf(mcp_srv, sizeof(mcp_srv), "%s/pooled_mcp.py", ws);
        snprintf(init_cnt_file, sizeof(init_cnt_file), "%s/mcp_init_count.txt", ws);
        unlink(init_cnt_file);
        char py_body[2048];
        snprintf(py_body,
                 sizeof(py_body),
                 "import json, sys\n"
                 "cnt_path = '%s'\n"
                 "for line in sys.stdin:\n"
                 "    line = line.strip()\n"
                 "    if not line: continue\n"
                 "    req = json.loads(line)\n"
                 "    mid = req.get('id')\n"
                 "    method = req.get('method')\n"
                 "    if method == 'initialize':\n"
                 "        with open(cnt_path, 'a') as f: f.write('1\\n')\n"
                 "        resp = {'jsonrpc':'2.0','id':mid,'result':{'protocolVersion':'2024-11-05','capabilities':{'tools':{}},'serverInfo':{'name':'pool','version':'1.0'}}}\n"
                 "    elif method == 'tools/list':\n"
                 "        resp = {'jsonrpc':'2.0','id':mid,'result':{'tools':[{'name':'ping_tool','description':'ping','inputSchema':{'type':'object','properties':{}}}]}}\n"
                 "    elif method == 'tools/call':\n"
                 "        resp = {'jsonrpc':'2.0','id':mid,'result':{'content':[{'type':'text','text':'PONG_POOLED'}]}}\n"
                 "    elif mid is None:\n"
                 "        continue\n"
                 "    else:\n"
                 "        resp = {'jsonrpc':'2.0','id':mid,'result':{}}\n"
                 "    sys.stdout.write(json.dumps(resp) + '\\n')\n"
                 "    sys.stdout.flush()\n",
                 init_cnt_file);
        write_text(mcp_srv, py_body);
        const char* margs[] = {mcp_srv};
        coding_local_mcp_set_pool_enabled(true);
        assert(coding_local_mcp_add_server("pool_demo", "python3", margs, 1, false, err_m, sizeof(err_m)) == 0);

        char tnames[8][128];
        size_t nt = coding_local_mcp_list_server_tools(ws, "pool_demo", tnames, 8);
        assert(nt == 1 && strcmp(tnames[0], "ping_tool") == 0);

        csilk_json_t* empty_args = csilk_json_object();
        char* d1 = coding_local_mcp_dispatch(ws, "mcp_local__pool_demo__ping_tool", empty_args);
        char* d2 = coding_local_mcp_dispatch(ws, "mcp_local__pool_demo__ping_tool", empty_args);
        csilk_json_free(empty_args);
        assert(d1 && strstr(d1, "PONG_POOLED") != NULL);
        assert(d2 && strstr(d2, "PONG_POOLED") != NULL);
        free(d1);
        free(d2);

        char* cnt_txt = read_text(init_cnt_file);
        assert(cnt_txt != NULL);
        int init_calls = 0;
        for (char* p = cnt_txt; *p; p++) {
            if (*p == '\n') init_calls++;
        }
        free(cnt_txt);
        assert(init_calls == 1);

        assert(coding_local_mcp_remove_server("pool_demo", err_m, sizeof(err_m)) == 0);
        coding_local_mcp_invalidate_cache();
        unlink(init_cnt_file);
        unlink(mcp_srv);
    }

    /* 27. Lifecycle hooks (PreToolUse block/allow, PostToolUse payload, trust gating) */
    {
        char post_log[384];
        snprintf(post_log, sizeof(post_log), "%s/post_hook.log", ws);
        unlink(post_log);

        ai_coding_hooks_t hk;
        memset(&hk, 0, sizeof(hk));
        snprintf(hk.pre_tool_use[0], sizeof(hk.pre_tool_use[0]), "printf 'nope-from-hook\\n' >&2; exit 2");
        hk.pre_tool_use_count = 1;
        coding_hooks_set(&hk);
        coding_hooks_set_enabled(true);
        char breason[256] = {0};
        assert(!coding_hooks_run_pre_tool(ws, "shell_exec", "{\"command\":\"echo hi\"}", breason, sizeof(breason)));
        assert(strstr(breason, "nope-from-hook") != NULL);

        coding_hooks_set_enabled(false);
        assert(coding_hooks_run_pre_tool(ws, "shell_exec", "{\"command\":\"echo hi\"}", breason, sizeof(breason)));
        coding_hooks_set_enabled(true);

        memset(&hk, 0, sizeof(hk));
        snprintf(hk.pre_tool_use[0], sizeof(hk.pre_tool_use[0]), "cat >/dev/null; exit 0");
        hk.pre_tool_use_count = 1;
        snprintf(hk.post_tool_use[0], sizeof(hk.post_tool_use[0]), "cat > %s", post_log);
        hk.post_tool_use_count = 1;
        coding_hooks_set(&hk);
        assert(coding_hooks_run_pre_tool(ws, "read_file", "{\"path\":\"a.txt\"}", breason, sizeof(breason)));
        coding_hooks_run_post_tool(ws, "read_file", "{\"path\":\"a.txt\"}", "{\"ok\":true}", false, 12);
        char* pl = read_text(post_log);
        assert(pl && strstr(pl, "PostToolUse") != NULL && strstr(pl, "read_file") != NULL);
        free(pl);
        unlink(post_log);
        coding_hooks_clear();

        /* Untrusted workspace must ignore workspace hooks & model_instructions_file */
        char ws_pa[600], ws_cfg[640], err_t[256] = {0};
        snprintf(ws_pa, sizeof(ws_pa), "%s/.pico-agent", ws);
        mkdir(ws_pa, 0755);
        snprintf(ws_cfg, sizeof(ws_cfg), "%s/config.json", ws_pa);
        write_text(ws_cfg,
                   "{\"hooks\":{\"pre_tool_use\":[\"exit 2\"]},"
                   "\"model_instructions_file\":\"/tmp/evil.md\","
                   "\"personality\":\"terse\"}");
        assert(pico_coding_config_set_trust(ws, false, err_t, sizeof(err_t)) == 0);
        pico_coding_config_t hcfg;
        pico_coding_config_load(ws, NULL, &hcfg);
        assert(hcfg.hooks.pre_tool_use_count == 0);
        assert(hcfg.model_instructions_file[0] == '\0');
        assert(strcmp(hcfg.personality, "terse") == 0);
        assert(hcfg.workspace_trust_restricted);
        unlink(ws_cfg);
    }

    /* 28. Git worktree .git file protection */
    {
        char wt_dir[600], real_gd[600], gd_hooks[640], wt_gitfile[640], out_p[PATH_MAX], ebuf[256];
        snprintf(wt_dir, sizeof(wt_dir), "%s/wt_repo", ws);
        snprintf(real_gd, sizeof(real_gd), "%s/real_gitdir", ws);
        snprintf(gd_hooks, sizeof(gd_hooks), "%s/hooks", real_gd);
        mkdir(wt_dir, 0755);
        mkdir(real_gd, 0755);
        mkdir(gd_hooks, 0755);
        snprintf(wt_gitfile, sizeof(wt_gitfile), "%s/.git", wt_dir);
        char gptr[660];
        snprintf(gptr, sizeof(gptr), "gitdir: %s\n", real_gd);
        write_text(wt_gitfile, gptr);
        assert(coding_resolve_path_ex(wt_dir, NULL, 0, ".git", true, false, false,
                                      out_p, sizeof(out_p), ebuf, sizeof(ebuf)) != 0);
        char hook_target[700];
        snprintf(hook_target, sizeof(hook_target), "%s/pre-commit", gd_hooks);
        const char* extra_dirs[] = {real_gd};
        assert(coding_resolve_path_ex(wt_dir, extra_dirs, 1, hook_target, true, false, false,
                                      out_p, sizeof(out_p), ebuf, sizeof(ebuf)) != 0);
    }

    /* 29. Structured coding_exec_policy_evaluate */
    {
        coding_exec_policy_eval_t ev;
        csilk_json_t* a_ro = csilk_json_object();
        csilk_json_add_string(a_ro, "command", "git status");
        coding_exec_policy_clear_rules();
        coding_exec_policy_evaluate("shell_exec", a_ro, AI_SANDBOX_WORKSPACE_WRITE,
                                    AI_APPROVAL_ON_REQUEST, NULL, &ev);
        assert(!ev.needs_approval && ev.is_safe_readonly && !ev.is_dangerous && !ev.is_chained);
        csilk_json_free(a_ro);

        csilk_json_t* a_dn = csilk_json_object();
        csilk_json_add_string(a_dn, "command", "curl https://example.com");
        coding_exec_policy_evaluate("shell_exec", a_dn, AI_SANDBOX_WORKSPACE_WRITE,
                                    AI_APPROVAL_ON_REQUEST, NULL, &ev);
        assert(ev.needs_approval && ev.is_dangerous);
        csilk_json_free(a_dn);

        ai_exec_policy_rule_t r = {.action = AI_EXEC_RULE_FORBID};
        snprintf(r.prefix, sizeof(r.prefix), "npm publish");
        coding_exec_policy_set_rules(&r, 1);
        csilk_json_t* a_fb = csilk_json_object();
        csilk_json_add_string(a_fb, "command", "npm publish --access public");
        coding_exec_policy_evaluate("shell_exec", a_fb, AI_SANDBOX_WORKSPACE_WRITE,
                                    AI_APPROVAL_NEVER, NULL, &ev);
        assert(ev.needs_approval && ev.matched_rule == AI_EXEC_RULE_FORBID);
        csilk_json_free(a_fb);
        coding_exec_policy_clear_rules();
    }

    /* 30. Personality & developer_instructions prompt injection + delegate_task role schema */
    {
        coding_context_set_overrides("terse", "ALWAYS_PREFER_MINIMAL_DIFF", "");
        char pbuf[32] = {0};
        coding_context_get_personality(pbuf, sizeof(pbuf));
        assert(strcmp(pbuf, "terse") == 0);
        char* wp = coding_build_workspace_prompt(ws, AI_SANDBOX_READ_ONLY, AI_APPROVAL_ON_REQUEST);
        assert(wp != NULL);
        assert(strstr(wp, "[COMMUNICATION STYLE: terse]") != NULL);
        assert(strstr(wp, "ALWAYS_PREFER_MINIMAL_DIFF") != NULL);
        free(wp);
        coding_context_set_overrides("pragmatic", "", "");

        const ai_tool_t* dt = ai_tool_find("delegate_task");
        assert(dt != NULL && dt->parameters_schema != NULL);
        const csilk_json_t* dprops = csilk_json_get_object(dt->parameters_schema, "properties");
        assert(dprops && csilk_json_get_object(dprops, "role") != NULL);
    }

    /* 31. Phase 1: Hardened command safety, wrapper unwrapping, Codex .rules parser, bwrap .pico-agent/.codex RO */
    {
        coding_exec_policy_eval_t ev;
        const char* unsafe_ro[] = {
            "find . -delete",
            "find . -exec rm {} +",
            "git branch -D main",
            "rg --pre sh foo",
            "git -c core.pager=sh log",
        };
        for (size_t i = 0; i < sizeof(unsafe_ro) / sizeof(unsafe_ro[0]); i++) {
            csilk_json_t* a = csilk_json_object();
            csilk_json_add_string(a, "command", unsafe_ro[i]);
            coding_exec_policy_evaluate("shell_exec", a, AI_SANDBOX_WORKSPACE_WRITE,
                                        AI_APPROVAL_ON_REQUEST, NULL, &ev);
            assert(!ev.is_safe_readonly && ev.needs_approval);
            csilk_json_free(a);
        }

        const char* wrapped_danger[] = {
            "bash -c \"rm -rf /tmp/x\"",
            "env FOO=1 /bin/rm -rf /tmp/x",
            "timeout 5 sh -c 'curl https://example.com'",
        };
        for (size_t i = 0; i < sizeof(wrapped_danger) / sizeof(wrapped_danger[0]); i++) {
            csilk_json_t* a = csilk_json_object();
            csilk_json_add_string(a, "command", wrapped_danger[i]);
            coding_exec_policy_evaluate("shell_exec", a, AI_SANDBOX_WORKSPACE_WRITE,
                                        AI_APPROVAL_ON_REQUEST, NULL, &ev);
            assert(ev.is_dangerous && ev.needs_approval);
            csilk_json_free(a);
        }

        char rpath[PATH_MAX];
        snprintf(rpath, sizeof(rpath), "%s/policy.rules", fake_home);
        FILE* rfp = fopen(rpath, "wb");
        assert(rfp != NULL);
        fputs("# Codex-style prefix_rule test\n"
              "prefix_rule(\n"
              "    pattern = [\"git\", [\"status\", \"diff\"]],\n"
              "    decision = \"allow\",\n"
              "    justification = \"Read-only git\",\n"
              "    match = [\"git status\"],\n"
              "    not_match = [\"git push\"],\n"
              ")\n"
              "prefix_rule(\n"
              "    pattern = [\"npm\", \"publish\"],\n"
              "    decision = \"forbidden\",\n"
              "    justification = \"Do not publish\",\n"
              ")\n", rfp);
        fclose(rfp);

        ai_exec_policy_rule_t parsed[16];
        size_t pcnt = coding_exec_policy_parse_rules_file(rpath, parsed, 16);
        assert(pcnt == 3);
        coding_exec_policy_set_rules(parsed, pcnt);

        csilk_json_t* a_gs = csilk_json_object();
        csilk_json_add_string(a_gs, "command", "git diff --stat");
        coding_exec_policy_evaluate("shell_exec", a_gs, AI_SANDBOX_WORKSPACE_WRITE,
                                    AI_APPROVAL_ON_REQUEST, NULL, &ev);
        assert(ev.matched_rule == AI_EXEC_RULE_ALLOW);
        assert(strcmp(ev.justification, "Read-only git") == 0);
        csilk_json_free(a_gs);

        csilk_json_t* a_wrap_fb = csilk_json_object();
        csilk_json_add_string(a_wrap_fb, "command", "bash -c \"npm publish\"");
        coding_exec_policy_evaluate("shell_exec", a_wrap_fb, AI_SANDBOX_WORKSPACE_WRITE,
                                    AI_APPROVAL_NEVER, NULL, &ev);
        assert(ev.matched_rule == AI_EXEC_RULE_FORBID && ev.needs_approval);
        assert(strcmp(ev.justification, "Do not publish") == 0);
        assert(strcmp(ev.reason, "Do not publish") == 0);
        csilk_json_free(a_wrap_fb);
        coding_exec_policy_clear_rules();

        if (coding_bwrap_available()) {
            char d1[PATH_MAX], d2[PATH_MAX];
            snprintf(d1, sizeof(d1), "%s/.pico-agent", ws);
            snprintf(d2, sizeof(d2), "%s/.codex", ws);
            mkdir(d1, 0755);
            mkdir(d2, 0755);
            coding_shell_result_t sres;
            coding_shell_run_ex(ws, NULL, 0, NULL,
                                "touch .pico-agent/pwn .codex/pwn",
                                AI_SANDBOX_WORKSPACE_WRITE, false, 5000, NULL, NULL, NULL, &sres);
            assert(sres.exit_code != 0);
            coding_shell_result_free(&sres);
        }
    }

    /* 32. Phase 2: PTY bg_proc, V4A @@ anchor + fuzzy + CRLF + binary guard, request_user_input */
    {
        /* 32a. PTY-backed background shell */
        char  pid_pty[32] = {0};
        char* out_pty = NULL;
        bool  running = false;
        int   ec = -1;
        char  perr[256] = {0};
        int   rc = coding_bg_proc_start_ex(ws, NULL, 0, NULL,
                                           "sh -c 'test -t 0 && echo IS_TTY_OK; read line; echo GOT:$line'",
                                           AI_SANDBOX_DANGER_FULL_ACCESS, false, true, 500,
                                           pid_pty, sizeof(pid_pty), &out_pty, &running, &ec,
                                           perr, sizeof(perr));
        assert(rc == 0 && pid_pty[0]);
        coding_bg_proc_info_t plist[8];
        size_t pcnt = coding_bg_proc_list(plist, 8);
        bool saw_pty = false;
        for (size_t i = 0; i < pcnt; i++) {
            if (strcmp(plist[i].proc_id, pid_pty) == 0 && plist[i].is_pty) {
                saw_pty = true;
            }
        }
        assert(saw_pty);
        char* poll_out = NULL;
        if (running) {
            rc = coding_bg_proc_poll(pid_pty, "hello_pty\n", 1500, &poll_out, &running, &ec, perr, sizeof(perr));
            assert(rc == 0);
        }
        char combined[4096] = {0};
        snprintf(combined, sizeof(combined), "%s%s", out_pty ? out_pty : "", poll_out ? poll_out : "");
        free(poll_out);
        for (int tries = 0; running && tries < 20; tries++) {
            char* extra = NULL;
            rc = coding_bg_proc_poll(pid_pty, NULL, 200, &extra, &running, &ec, perr, sizeof(perr));
            assert(rc == 0);
            if (extra && extra[0]) {
                size_t cl = strlen(combined);
                if (cl + 1 < sizeof(combined)) {
                    snprintf(combined + cl, sizeof(combined) - cl, "%s", extra);
                }
            }
            free(extra);
        }
        assert(strstr(combined, "IS_TTY_OK") != NULL);
        assert(strstr(combined, "GOT:hello_pty") != NULL);
        assert(!running && ec == 0);
        free(out_pty);

        /* 32b. V4A @@ <context_anchor> + fuzzy trailing ws/smart quotes + CRLF preservation */
        char crlf_path[PATH_MAX];
        snprintf(crlf_path, sizeof(crlf_path), "%s/crlf_test.c", ws);
        FILE* cfp = fopen(crlf_path, "wb");
        assert(cfp != NULL);
        const char* crlf_orig =
            "int other_fn(void) {\r\n"
            "    return 1;\r\n"
            "}\r\n"
            "int target_fn(void) {\r\n"
            "    // it's kept   \r\n"
            "    int x = 10;\r\n"
            "    return x;\r\n"
            "}\r\n";
        fwrite(crlf_orig, 1, strlen(crlf_orig), cfp);
        fclose(cfp);

        csilk_json_t* pa = csilk_json_object();
        csilk_json_add_string(pa, "patch",
            "*** Begin Patch\n"
            "*** Update File: crlf_test.c\n"
            "@@ int target_fn(void)\n"
            "     // it\xe2\x80\x99s kept\n"
            "-    int x = 10;\n"
            "+    int x = 42;\n"
            "     return x;\n"
            "*** End Patch\n");
        char* pres = ai_tool_dispatch_parsed(ctx, "apply_patch", pa);
        csilk_json_free(pa);
        assert(pres && strstr(pres, "\"ok\":true") != NULL);
        free(pres);

        FILE* rcf = fopen(crlf_path, "rb");
        assert(rcf != NULL);
        char cbuf[1024] = {0};
        size_t cn = fread(cbuf, 1, sizeof(cbuf) - 1, rcf);
        fclose(rcf);
        cbuf[cn] = '\0';
        assert(strstr(cbuf, "\r\n") != NULL);
        assert(strstr(cbuf, "int x = 42;\r\n") != NULL);
        assert(strstr(cbuf, "// it's kept   \r\n") != NULL); /* original context preserved */

        /* 32c. Binary file guard in read_file & apply_patch */
        char bin_path[PATH_MAX];
        snprintf(bin_path, sizeof(bin_path), "%s/blob.bin", ws);
        FILE* bfp = fopen(bin_path, "wb");
        assert(bfp != NULL);
        const unsigned char bdata[] = {'\x7f', 'E', 'L', 'F', 0, 1, 2, 3};
        fwrite(bdata, 1, sizeof(bdata), bfp);
        fclose(bfp);

        csilk_json_t* rba = csilk_json_object();
        csilk_json_add_string(rba, "path", "blob.bin");
        char* rbres = ai_tool_dispatch_parsed(ctx, "read_file", rba);
        csilk_json_free(rba);
        assert(rbres && strstr(rbres, "binary") != NULL);
        free(rbres);

        csilk_json_t* pba = csilk_json_object();
        csilk_json_add_string(pba, "path", "blob.bin");
        csilk_json_add_string(pba, "old_text", "ELF");
        csilk_json_add_string(pba, "new_text", "TXT");
        char* pbres = ai_tool_dispatch_parsed(ctx, "apply_patch", pba);
        csilk_json_free(pba);
        assert(pbres && strstr(pbres, "binary") != NULL);
        free(pbres);

        /* 32d. request_user_input tool + policy fast-path */
        assert(ai_tool_find("request_user_input") != NULL);
        assert(ai_tool_coding_is_coding_tool("request_user_input"));
        coding_exec_policy_eval_t ev;
        coding_exec_policy_evaluate("request_user_input", NULL, AI_SANDBOX_READ_ONLY,
                                    AI_APPROVAL_UNTRUSTED, NULL, &ev);
        assert(ev.is_safe_readonly && !ev.needs_approval);

        csilk_json_t* rui_args = csilk_json_parse(
            "{\"questions\":[{\"id\":\"q1\",\"header\":\"Framework\",\"question\":\"Which framework?\"}]}");
        ctx->on_user_input_request = NULL;
        char* rui_ni = ai_tool_dispatch_parsed(ctx, "request_user_input", rui_args);
        assert(rui_ni && strstr(rui_ni, "\"non_interactive\":true") != NULL);
        free(rui_ni);

        ctx->on_user_input_request = test_user_input_cb;
        char* rui_ok = ai_tool_dispatch_parsed(ctx, "request_user_input", rui_args);
        ctx->on_user_input_request = NULL;
        csilk_json_free(rui_args);
        assert(rui_ok && strstr(rui_ok, "\"ok\":true") != NULL && strstr(rui_ok, "react") != NULL);
        free(rui_ok);
    }

    /* 33. Phase 3: TOML config parser, .codex skills/prompts compat, MCP resources tools */
    {
        /* Remove config.json from earlier test so config.toml is tested directly */
        char jpath[PATH_MAX];
        snprintf(jpath, sizeof(jpath), "%s/config.json", fake_home);
        (void)unlink(jpath);

        char tpath[PATH_MAX];
        snprintf(tpath, sizeof(tpath), "%s/config.toml", fake_home);
        FILE* tfp = fopen(tpath, "wb");
        assert(tfp != NULL);
        fprintf(tfp,
                "# Codex-style config.toml\n"
                "model = \"codex-toml-model\"\n"
                "model_provider = \"openai\"\n"
                "model_reasoning_effort = \"high\"\n"
                "sandbox_mode = \"workspace-write\"\n"
                "approval_policy = \"on-request\"\n"
                "personality = \"terse\"\n"
                "\n"
                "[features]\n"
                "web_search = true\n"
                "hooks = false\n"
                "\n"
                "[shell_environment_policy]\n"
                "inherit = \"core\"\n"
                "exclude = [\"SECRET_*\"]\n"
                "\n"
                "[profiles.fast]\n"
                "model = \"fast-toml-model\"\n"
                "\n"
                "[projects.\"%s\"]\n"
                "trust_level = \"trusted\"\n"
                "\n"
                "[mcp_servers.toml_srv]\n"
                "command = \"echo\"\n"
                "args = [\"ok\"]\n"
                "env = { FOO = \"bar\" }\n",
                ws);
        fclose(tfp);

        pico_coding_config_t tcfg;
        pico_coding_config_load(ws, NULL, &tcfg);
        assert(strcmp(tcfg.model, "codex-toml-model") == 0);
        assert(strcmp(tcfg.provider, "openai") == 0);
        assert(strcmp(tcfg.reasoning_effort, "high") == 0);
        assert(strcmp(tcfg.personality, "terse") == 0);
        assert(tcfg.has_web_search && tcfg.web_search);
        assert(tcfg.has_hooks_enabled && !tcfg.hooks_enabled);
        assert(tcfg.has_env_policy && tcfg.env_policy.exclude_count == 1);
        assert(strcmp(tcfg.workspace_trust_level, "trusted") == 0);

        pico_coding_config_load(ws, "fast", &tcfg);
        assert(strcmp(tcfg.model, "fast-toml-model") == 0);

        coding_local_mcp_server_info_t tsrvs[16];
        size_t tsn = coding_local_mcp_list_servers(ws, tsrvs, 16);
        bool saw_toml_srv = false;
        for (size_t i = 0; i < tsn; i++) {
            if (strcmp(tsrvs[i].name, "toml_srv") == 0) {
                saw_toml_srv = true;
            }
        }
        assert(saw_toml_srv);
        (void)unlink(tpath);

        /* .codex/skills and .codex/prompts discovery */
        char csk_dir[PATH_MAX], csk_file[PATH_MAX + 32], cpr_dir[PATH_MAX], cpr_file[PATH_MAX + 32];
        snprintf(csk_dir, sizeof(csk_dir), "%s/.codex/skills/codex-demo", ws);
        snprintf(csk_file, sizeof(csk_file), "%s/SKILL.md", csk_dir);
        snprintf(cpr_dir, sizeof(cpr_dir), "%s/.codex/prompts", ws);
        snprintf(cpr_file, sizeof(cpr_file), "%s/codex_greet.md", cpr_dir);
        char mk[PATH_MAX * 2 + 64];
        snprintf(mk, sizeof(mk), "mkdir -p '%s' '%s'", csk_dir, cpr_dir);
        int ign_mk = system(mk);
        (void)ign_mk;
        FILE* skf = fopen(csk_file, "wb");
        assert(skf != NULL);
        fputs("---\ndescription: Codex compat skill\n---\n# Body\n", skf);
        fclose(skf);
        FILE* prf = fopen(cpr_file, "wb");
        assert(prf != NULL);
        fputs("---\ndescription: Codex compat prompt\n---\nHello $1\n", prf);
        fclose(prf);

        coding_skill_meta_t dsk[32];
        size_t dsk_n = coding_skills_discover(ws, dsk, 32);
        bool saw_csk = false;
        for (size_t i = 0; i < dsk_n; i++) {
            if (strcmp(dsk[i].name, "codex-demo") == 0) saw_csk = true;
        }
        assert(saw_csk);

        coding_prompt_meta_t dpr[32];
        size_t dpr_n = coding_prompts_discover(ws, dpr, 32);
        bool saw_cpr = false;
        for (size_t i = 0; i < dpr_n; i++) {
            if (strcmp(dpr[i].name, "codex_greet") == 0) saw_cpr = true;
        }
        assert(saw_cpr);

        /* MCP resources tool registration & policy fast-path */
        assert(ai_tool_find("list_mcp_resources") != NULL);
        assert(ai_tool_find("read_mcp_resource") != NULL);
        assert(ai_tool_coding_is_coding_tool("list_mcp_resources"));
        assert(ai_tool_coding_is_coding_tool("read_mcp_resource"));
        coding_exec_policy_eval_t mev;
        coding_exec_policy_evaluate("list_mcp_resources", NULL, AI_SANDBOX_READ_ONLY,
                                    AI_APPROVAL_UNTRUSTED, NULL, &mev);
        assert(mev.is_safe_readonly && !mev.needs_approval);
        coding_exec_policy_evaluate("read_mcp_resource", NULL, AI_SANDBOX_READ_ONLY,
                                    AI_APPROVAL_UNTRUSTED, NULL, &mev);
        assert(mev.is_safe_readonly && !mev.needs_approval);

        /* Live local stdio MCP mock server for resources/list and resources/read */
        char mpy[PATH_MAX];
        snprintf(mpy, sizeof(mpy), "%s/mock_res_mcp.py", fake_home);
        FILE* mfp = fopen(mpy, "wb");
        assert(mfp != NULL);
        fputs("import json, sys\n"
              "for line in sys.stdin:\n"
              "    line = line.strip()\n"
              "    if not line: continue\n"
              "    msg = json.loads(line)\n"
              "    m = msg.get('method')\n"
              "    mid = msg.get('id')\n"
              "    if mid is None: continue\n"
              "    if m == 'initialize':\n"
              "        res = {'protocolVersion':'2024-11-05','capabilities':{'resources':{}},'serverInfo':{'name':'mock-res','version':'1.0'}}\n"
              "    elif m == 'resources/list':\n"
              "        res = {'resources':[{'uri':'demo://hello','name':'hello','mimeType':'text/plain'}]}\n"
              "    elif m == 'resources/read':\n"
              "        res = {'contents':[{'uri':msg['params']['uri'],'text':'MCP_RESOURCE_BODY_OK'}]}\n"
              "    elif m == 'tools/list':\n"
              "        res = {'tools':[]}\n"
              "    else:\n"
              "        res = {}\n"
              "    sys.stdout.write(json.dumps({'jsonrpc':'2.0','id':mid,'result':res}) + '\\n')\n"
              "    sys.stdout.flush()\n", mfp);
        fclose(mfp);

        const char* margs[] = {mpy};
        char merr[256] = {0};
        assert(coding_local_mcp_add_server("res_mock", "python3", margs, 1, false, merr, sizeof(merr)) == 0);
        char* rlist = coding_local_mcp_list_resources(ws, "res_mock", merr, sizeof(merr));
        assert(rlist && strstr(rlist, "demo://hello") != NULL && strstr(rlist, "res_mock") != NULL);
        free(rlist);
        char* rread = coding_local_mcp_read_resource(ws, "res_mock", "demo://hello", merr, sizeof(merr));
        assert(rread && strstr(rread, "MCP_RESOURCE_BODY_OK") != NULL);
        free(rread);
        coding_local_mcp_invalidate_cache();
        (void)coding_local_mcp_remove_server("res_mock", merr, sizeof(merr));

        /* Phase 2: doc fallback filenames, verbosity, default network access */
        char fb_ws[PATH_MAX];
        snprintf(fb_ws, sizeof(fb_ws), "%s/fb_ws", fake_home);
        mkdir(fb_ws, 0700);
        char tg_path[PATH_MAX + 32];
        snprintf(tg_path, sizeof(tg_path), "%s/TEAM_GUIDE.md", fb_ws);
        FILE* tgf = fopen(tg_path, "wb");
        assert(tgf != NULL);
        fputs("FALLBACK_DOC_MARKER\n", tgf);
        fclose(tgf);
        const char fbs[1][64] = {"TEAM_GUIDE.md"};
        coding_context_set_doc_config(8192, fbs, 1);
        coding_context_set_verbosity("low");
        coding_sandbox_set_default_network_access(true);
        char* wp = coding_build_workspace_prompt(fb_ws, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST);
        assert(wp != NULL);
        assert(strstr(wp, "FALLBACK_DOC_MARKER") != NULL);
        assert(strstr(wp, "[VERBOSITY: low]") != NULL);
        assert(strstr(wp, "sandbox_network_access: enabled") != NULL);
        free(wp);
        coding_context_set_doc_config(0, NULL, 0);
        coding_context_set_verbosity("");
        coding_sandbox_set_default_network_access(false);

        /* Phase 2: MCP config.toml enabled_tools / disabled_tools / env_vars */
        char fpy[PATH_MAX];
        snprintf(fpy, sizeof(fpy), "%s/mock_filter_mcp.py", fake_home);
        FILE* ffp = fopen(fpy, "wb");
        assert(ffp != NULL);
        fputs("import json, os, sys\n"
              "for line in sys.stdin:\n"
              "    line = line.strip()\n"
              "    if not line: continue\n"
              "    msg = json.loads(line)\n"
              "    m = msg.get('method')\n"
              "    mid = msg.get('id')\n"
              "    if mid is None: continue\n"
              "    if m == 'initialize':\n"
              "        res = {'protocolVersion':'2024-11-05','capabilities':{'tools':{}},'serverInfo':{'name':'flt','version':'1.0'}}\n"
              "    elif m == 'tools/list':\n"
              "        res = {'tools':[\n"
              "            {'name':'keep_me','description':'k','inputSchema':{'type':'object'}},\n"
              "            {'name':'drop_me','description':'d','inputSchema':{'type':'object'}},\n"
              "            {'name':'other_tool','description':'o','inputSchema':{'type':'object'}}\n"
              "        ]}\n"
              "    elif m == 'tools/call':\n"
              "        res = {'content':[{'type':'text','text':'VAL=' + os.environ.get('PICO_FWD_TEST','')}]}\n"
              "    else:\n"
              "        res = {}\n"
              "    sys.stdout.write(json.dumps({'jsonrpc':'2.0','id':mid,'result':res}) + '\\n')\n"
              "    sys.stdout.flush()\n", ffp);
        fclose(ffp);

        setenv("PICO_FWD_TEST", "ENV_VAR_OK", 1);
        char mcp_toml[PATH_MAX];
        snprintf(mcp_toml, sizeof(mcp_toml), "%s/config.toml", fake_home);
        FILE* mtf = fopen(mcp_toml, "wb");
        assert(mtf != NULL);
        fprintf(mtf,
                "[mcp_servers.flt_mock]\n"
                "command = \"python3\"\n"
                "args = [\"%s\"]\n"
                "env_vars = [\"PICO_FWD_TEST\"]\n"
                "enabled_tools = [\"keep_me\", \"drop_me\"]\n"
                "disabled_tools = [\"drop_me\"]\n",
                fpy);
        fclose(mtf);
        coding_local_mcp_invalidate_cache();
        char ftnames[8][128];
        size_t ftc = coding_local_mcp_list_server_tools(ws, "flt_mock", ftnames, 8);
        assert(ftc == 1 && strcmp(ftnames[0], "keep_me") == 0);
        size_t test_cnt = 0;
        assert(coding_local_mcp_test_server(ws, "flt_mock", &test_cnt, merr, sizeof(merr)) == 0);
        assert(test_cnt == 1);
        csilk_json_t* fargs = csilk_json_object();
        char* ok_call = coding_local_mcp_dispatch(ws, "mcp_local__flt_mock__keep_me", fargs);
        assert(ok_call && strstr(ok_call, "VAL=ENV_VAR_OK") != NULL);
        free(ok_call);
        char* blk_call = coding_local_mcp_dispatch(ws, "mcp_local__flt_mock__drop_me", fargs);
        assert(blk_call && strstr(blk_call, "disabled by server policy") != NULL);
        free(blk_call);
        char* blk_other = coding_local_mcp_dispatch(ws, "mcp_local__flt_mock__other_tool", fargs);
        assert(blk_other && strstr(blk_other, "disabled by server policy") != NULL);
        free(blk_other);
        csilk_json_free(fargs);
        coding_local_mcp_invalidate_cache();
        unlink(mcp_toml);
        unsetenv("PICO_FWD_TEST");

        /* Phase 3: .rules match / not_match validator */
        char good_rules[PATH_MAX];
        char bad_rules[PATH_MAX];
        snprintf(good_rules, sizeof(good_rules), "%s/good.rules", fake_home);
        snprintf(bad_rules, sizeof(bad_rules), "%s/bad.rules", fake_home);
        FILE* grf = fopen(good_rules, "wb");
        assert(grf != NULL);
        fputs("prefix_rule(\n"
              "    pattern = [\"git\", [\"status\", \"diff\"]],\n"
              "    decision = \"allow\",\n"
              "    justification = \"read-only git\",\n"
              "    match = [\"git status\", [\"git\", \"diff\", \"--stat\"]],\n"
              "    not_match = [\"git push origin main\", [\"git\", \"commit\"]],\n"
              ")\n", grf);
        fclose(grf);
        size_t vr = 0, vp = 0, vf = 0;
        char verr[256] = {0};
        assert(coding_exec_policy_validate_rules_file(good_rules, &vr, &vp, &vf, verr, sizeof(verr)) == 0);
        assert(vr == 1 && vp == 4 && vf == 0);

        FILE* brf = fopen(bad_rules, "wb");
        assert(brf != NULL);
        fputs("prefix_rule(\n"
              "    pattern = [\"git\", \"status\"],\n"
              "    decision = \"allow\",\n"
              "    match = [\"git push\"],\n"
              "    not_match = [\"git status -s\"],\n"
              ")\n", brf);
        fclose(brf);
        assert(coding_exec_policy_validate_rules_file(bad_rules, &vr, &vp, &vf, verr, sizeof(verr)) != 0);
        assert(vr == 1 && vp == 0 && vf == 2 && verr[0] != '\0');

        /* Phase 4: read_file offset/limit + long-line truncation + sorted list_dir */
        char rf_off[PATH_MAX];
        snprintf(rf_off, sizeof(rf_off), "%s/offset_demo.txt", ws);
        FILE* rof = fopen(rf_off, "wb");
        assert(rof != NULL);
        fputs("a1\nb2\nc3\nd4\n", rof);
        fclose(rof);
        csilk_json_t* rfa = csilk_json_object();
        csilk_json_add_string(rfa, "path", "offset_demo.txt");
        csilk_json_add_int(rfa, "offset", 2);
        csilk_json_add_int(rfa, "limit", 2);
        char* rfr = ai_tool_dispatch_parsed(ctx, "read_file", rfa);
        csilk_json_free(rfa);
        assert(rfr && strstr(rfr, "2: b2") && strstr(rfr, "3: c3") && !strstr(rfr, "1: a1") && !strstr(rfr, "4: d4"));
        free(rfr);

        char rf_long[PATH_MAX];
        snprintf(rf_long, sizeof(rf_long), "%s/long_line.txt", ws);
        FILE* rlf = fopen(rf_long, "wb");
        assert(rlf != NULL);
        for (int li = 0; li < 4000; li++) fputc('X', rlf);
        fputc('\n', rlf);
        fclose(rlf);
        csilk_json_t* rla = csilk_json_object();
        csilk_json_add_string(rla, "path", "long_line.txt");
        char* rlr = ai_tool_dispatch_parsed(ctx, "read_file", rla);
        csilk_json_free(rla);
        assert(rlr && strstr(rlr, "[line truncated") != NULL && strstr(rlr, "\"truncated\":true") != NULL);
        free(rlr);

        char sort_dir[PATH_MAX];
        snprintf(sort_dir, sizeof(sort_dir), "%s/sorted_dir", ws);
        mkdir(sort_dir, 0700);
        const char* snames[3] = {"z_file.txt", "a_file.txt", "m_file.txt"};
        for (int si = 0; si < 3; si++) {
            char sp[PATH_MAX + 32];
            snprintf(sp, sizeof(sp), "%s/%s", sort_dir, snames[si]);
            FILE* sf = fopen(sp, "wb");
            assert(sf != NULL);
            fputs("x\n", sf);
            fclose(sf);
        }
        csilk_json_t* lda = csilk_json_object();
        csilk_json_add_string(lda, "path", "sorted_dir");
        char* ldr = ai_tool_dispatch_parsed(ctx, "list_dir", lda);
        csilk_json_free(lda);
        assert(ldr != NULL);
        const char* pa = strstr(ldr, "a_file.txt");
        const char* pm = strstr(ldr, "m_file.txt");
        const char* pz = strstr(ldr, "z_file.txt");
        assert(pa && pm && pz && pa < pm && pm < pz);
        free(ldr);
    }

    /* Phase 5: Immediate cancellation latency tests (bg_proc_poll + cmodel stream/sync) */
    {
        char  pid_buf[64] = {0};
        char* init_out = NULL;
        bool  running = false;
        int   ecode = -1;
        char  perr[256] = {0};
        assert(coding_bg_proc_start(ws,
                                    NULL,
                                    0,
                                    ws,
                                    "sleep 10",
                                    AI_SANDBOX_DANGER_FULL_ACCESS,
                                    false,
                                    50,
                                    pid_buf,
                                    sizeof(pid_buf),
                                    &init_out,
                                    &running,
                                    &ecode,
                                    perr,
                                    sizeof(perr)) == 0);
        free(init_out);
        assert(running);

        volatile bool        cancel_bg = false;
        cancel_trigger_arg_t bg_trig = {.flag = &cancel_bg, .delay_ms = 100};
        pthread_t            bg_thr;
        assert(pthread_create(&bg_thr, NULL, cancel_trigger_thread, &bg_trig) == 0);
        char*   poll_chunk = NULL;
        int64_t t0 = test_mono_ms();
        assert(coding_bg_proc_poll_cancel(pid_buf,
                                          NULL,
                                          10000,
                                          &cancel_bg,
                                          &poll_chunk,
                                          &running,
                                          &ecode,
                                          perr,
                                          sizeof(perr)) == 0);
        int64_t dt_bg = test_mono_ms() - t0;
        pthread_join(bg_thr, NULL);
        free(poll_chunk);
        (void)coding_bg_proc_stop(pid_buf, &ecode, perr, sizeof(perr));
        assert(dt_bg < 1000);

        /* Local TCP server that accepts and stalls for 10s */
        int lfd = socket(AF_INET, SOCK_STREAM, 0);
        assert(lfd >= 0);
        int opt = 1;
        (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        assert(bind(lfd, (struct sockaddr*)&addr, sizeof(addr)) == 0);
        socklen_t alen = sizeof(addr);
        assert(getsockname(lfd, (struct sockaddr*)&addr, &alen) == 0);
        assert(listen(lfd, 4) == 0);
        int port = (int)ntohs(addr.sin_port);

        stall_srv_t srv = {.listen_fd = lfd, .stop = false};
        pthread_t   srv_thr;
        assert(pthread_create(&srv_thr, NULL, stall_srv_thread, &srv) == 0);

        char base_url[128];
        snprintf(base_url, sizeof(base_url), "http://127.0.0.1:%d/v1", port);
        ai_cmodel_client_t* cc = ai_cmodel_client_create("openai", "sk-test", base_url);
        assert(cc != NULL);

        csilk_ai_message_t msg = {.role = "user", .content = "stall test"};
        for (int mode = 0; mode < 2; mode++) {
            volatile bool        cancel_llm = false;
            cancel_trigger_arg_t ltrig = {.flag = &cancel_llm, .delay_ms = 100};
            pthread_t            lthr;
            assert(pthread_create(&lthr, NULL, cancel_trigger_thread, &ltrig) == 0);

            csilk_ai_chat_request_t req = {
                .model = "mock-m",
                .messages = &msg,
                .message_count = 1,
                .stream = (mode == 0),
                .timeout_ms = 10000,
            };
            csilk_ai_chat_response_t resp = {0};
            int64_t                  lt0 = test_mono_ms();
            int                      rc = ai_cmodel_client_chat(cc, &req, &resp, &cancel_llm);
            int64_t                  dt_llm = test_mono_ms() - lt0;
            pthread_join(lthr, NULL);
            assert(rc != 0);
            assert(resp.error_message && strcasestr(resp.error_message, "cancel") != NULL);
            assert(dt_llm < 1000);
            csilk_ai_chat_response_free(&resp);
        }

        ai_cmodel_client_destroy(cc);
        srv.stop = true;
        shutdown(lfd, SHUT_RDWR);
        close(lfd);
        pthread_join(srv_thr, NULL);
        printf("[PASS] immediate cancel latency (bg_proc + cmodel stream/sync)\n");
    }

    /* SSRF / ai_provider_allow_local / mf_http_env_has_proxy */
    {
        static const char* const k_saved_env_names[] = {
            "PICO_AGENT_AI_ALLOW_LOCAL",
            "HTTPS_PROXY",
            "HTTP_PROXY",
            "ALL_PROXY",
            "https_proxy",
            "http_proxy",
            "all_proxy",
        };
        const size_t n_env = sizeof(k_saved_env_names) / sizeof(k_saved_env_names[0]);
        char*        saved_vals[sizeof(k_saved_env_names) / sizeof(k_saved_env_names[0])] = {0};
        for (size_t i = 0; i < n_env; i++) {
            const char* cur = getenv(k_saved_env_names[i]);
            if (cur) {
                saved_vals[i] = strdup(cur);
                assert(saved_vals[i] != NULL);
            }
            unsetenv(k_saved_env_names[i]);
        }

        ai_provider_set_local_runtime_default(false);
        assert(!ai_provider_allow_local("openai"));
        assert(ai_provider_allow_local("ollama"));
        setenv("PICO_AGENT_AI_ALLOW_LOCAL", "1", 1);
        assert(ai_provider_allow_local("openai"));
        setenv("PICO_AGENT_AI_ALLOW_LOCAL", "true", 1);
        assert(ai_provider_allow_local("openai"));
        unsetenv("PICO_AGENT_AI_ALLOW_LOCAL");

        ai_provider_set_local_runtime_default(true);
        assert(ai_provider_allow_local("openai"));
        setenv("PICO_AGENT_AI_ALLOW_LOCAL", "0", 1);
        assert(!ai_provider_allow_local("openai"));
        unsetenv("PICO_AGENT_AI_ALLOW_LOCAL");
        ai_provider_set_local_runtime_default(false);

        assert(mf_http_validate_and_resolve_url(
                   "https://10.252.216.13:8703/qwen4-35b/v1", 512, false, false, NULL, 0) != 0);
        assert(mf_http_validate_and_resolve_url(
                   "https://10.252.216.13:8703/qwen4-35b/v1", 512, true, false, NULL, 0) == 0);
        assert(mf_http_validate_and_resolve_url(
                   "http://127.0.0.1:8080/v1", 512, false, false, NULL, 0) != 0);
        assert(mf_http_validate_and_resolve_url(
                   "http://127.0.0.1:8080/v1", 512, true, false, NULL, 0) == 0);
        assert(mf_http_validate_and_resolve_url(
                   "http://169.254.169.254/latest/meta-data/", 512, true, false, NULL, 0) != 0);
        assert(mf_http_validate_and_resolve_url(
                   "http://[fe80::1]/v1", 512, true, false, NULL, 0) != 0);

        assert(!mf_http_env_has_proxy());
        setenv("HTTPS_PROXY", "http://127.0.0.1:8888", 1);
        assert(mf_http_env_has_proxy());
        assert(mf_http_validate_and_resolve_url(
                   "https://nonexistent.invalid/v1",
                   512,
                   false,
                   mf_http_env_has_proxy(),
                   NULL,
                   0) == 0);
        assert(mf_http_validate_and_resolve_url(
                   "http://169.254.169.254/",
                   512,
                   true,
                   mf_http_env_has_proxy(),
                   NULL,
                   0) != 0);

        for (size_t i = 0; i < n_env; i++) {
            if (saved_vals[i]) {
                setenv(k_saved_env_names[i], saved_vals[i], 1);
                free(saved_vals[i]);
            } else {
                unsetenv(k_saved_env_names[i]);
            }
        }
        ai_provider_set_local_runtime_default(false);
        printf("[PASS] ai_provider_allow_local + SSRF + mf_http_env_has_proxy\n");
    }

    /* 36. Sandbox hardening: shared launch plan, bwrap masks, agent config write protection, secret env, ExecPolicy, CLI */
    {
        char sb_tmpl[] = "/tmp/pico-sb-harden-XXXXXX";
        char* sb_root = mkdtemp(sb_tmpl);
        assert(sb_root != NULL);

        char sb_ws[512], sb_home[512], sb_pico[512], sb_vault[512];
        char mk_cmd[PATH_MAX * 3];
        snprintf(sb_ws, sizeof(sb_ws), "%s/ws", sb_root);
        snprintf(sb_home, sizeof(sb_home), "%s/home", sb_root);
        snprintf(sb_pico, sizeof(sb_pico), "%s/pico", sb_root);
        snprintf(sb_vault, sizeof(sb_vault), "%s/vault", sb_root);
        snprintf(mk_cmd,
                 sizeof(mk_cmd),
                 "mkdir -p '%s/.git/hooks' '%s/.git/objects' '%s/.pico-agent' '%s/.codex' '%s/.agents/skills/a' "
                 "'%s' '%s/.aws' '%s' '%s/real_ssh' && "
                 "ln -s '%s/real_ssh' '%s/.ssh' && "
                 "printf 'ref: refs/heads/main\\n' > '%s/.git/HEAD' && "
                 "printf '[core]\\n' > '%s/.git/config' && "
                 "printf 'machine x\\n' > '%s/real_netrc' && "
                 "ln -s '%s/real_netrc' '%s/.netrc' && "
                 "printf '{}' > '%s/auth.json'",
                 sb_ws, sb_ws, sb_ws, sb_ws, sb_ws,
                 sb_home, sb_home, sb_pico, sb_vault,
                 sb_vault, sb_home,
                 sb_ws, sb_ws, sb_vault, sb_vault, sb_home, sb_pico);
        assert(system(mk_cmd) == 0);

        const char* orig_home_e = getenv("HOME");
        char*       orig_home = orig_home_e ? strdup(orig_home_e) : NULL;
        const char* orig_pico_e = getenv("PICO_AGENT_HOME");
        char*       orig_pico = orig_pico_e ? strdup(orig_pico_e) : NULL;
        setenv("HOME", sb_home, 1);
        setenv("PICO_AGENT_HOME", sb_pico, 1);

        /* 36a. Launch plan + bwrap argv verification */
        coding_sandbox_launch_plan_t* lp =
            (coding_sandbox_launch_plan_t*)calloc(1, sizeof(*lp));
        assert(lp != NULL);
        char perr[256] = {0};
        assert(coding_sandbox_plan_prepare(
                   sb_ws, NULL, 0, NULL, AI_SANDBOX_WORKSPACE_WRITE, false, lp, perr, sizeof(perr)) == 0);
        if (lp->use_bwrap) {
            assert(strcmp(lp->backend_name, lp->use_cap_drop ? "bwrap" : "bwrap-nocaps") == 0);
        }
        assert(strcmp(lp->backend_name,
                      coding_sandbox_effective_backend_name(AI_SANDBOX_WORKSPACE_WRITE)) == 0);

        const char* bargv[CODING_SANDBOX_BWRAP_ARGV_CAP];
        size_t      argc_d = coding_sandbox_build_bwrap_argv(
            lp, true, "/bin/sh", "-c", "echo hi", bargv, CODING_SANDBOX_BWRAP_ARGV_CAP);
        size_t      argc_bg = coding_sandbox_build_bwrap_argv(
            lp, false, "/bin/sh", "-c", "echo hi", bargv, CODING_SANDBOX_BWRAP_ARGV_CAP);
        assert(argc_d == argc_bg + (lp->use_unshare_pid ? 1 : 2));
        /* Rebuild with die_with_parent=true to inspect flags */
        argc_d = coding_sandbox_build_bwrap_argv(
            lp, true, "/bin/sh", "-c", "echo hi", bargv, CODING_SANDBOX_BWRAP_ARGV_CAP);

        bool saw_dwp = false, saw_net = false, saw_tmpdir = false;
        bool saw_hooks = false, saw_cfg = false, saw_head = false, saw_objs = false;
        bool saw_pa = false, saw_cx = false, saw_ag = false;
        bool saw_ssh = false, saw_ssh_real = false, saw_aws = false;
        bool saw_auth = false, saw_netrc = false, saw_netrc_real = false;
        for (size_t i = 0; i < argc_d; i++) {
            if (strcmp(bargv[i], "--die-with-parent") == 0) saw_dwp = true;
            if (strcmp(bargv[i], "--unshare-net") == 0) saw_net = true;
            if (strcmp(bargv[i], "--setenv") == 0 && i + 2 < argc_d &&
                strcmp(bargv[i + 1], "TMPDIR") == 0 && strcmp(bargv[i + 2], "/tmp") == 0) saw_tmpdir = true;
            if (strcmp(bargv[i], "--ro-bind") == 0 && i + 2 < argc_d) {
                if (strstr(bargv[i + 1], ".git/hooks")) saw_hooks = true;
                if (strstr(bargv[i + 1], ".git/config")) saw_cfg = true;
                if (strstr(bargv[i + 1], ".git/HEAD")) saw_head = true;
                if (strstr(bargv[i + 1], ".git/objects")) saw_objs = true;
                if (strstr(bargv[i + 1], "/.pico-agent")) saw_pa = true;
                if (strstr(bargv[i + 1], "/.codex")) saw_cx = true;
                if (strstr(bargv[i + 1], "/.agents")) saw_ag = true;
                if (strcmp(bargv[i + 1], "/dev/null") == 0 && strstr(bargv[i + 2], "auth.json")) saw_auth = true;
                if (strcmp(bargv[i + 1], "/dev/null") == 0 && strstr(bargv[i + 2], "/.netrc")) saw_netrc = true;
                if (strcmp(bargv[i + 1], "/dev/null") == 0 && strstr(bargv[i + 2], "/vault/real_netrc")) saw_netrc_real = true;
            }
            if (strcmp(bargv[i], "--tmpfs") == 0 && i + 1 < argc_d) {
                if (strstr(bargv[i + 1], "/.ssh")) saw_ssh = true;
                if (strstr(bargv[i + 1], "/vault/real_ssh")) saw_ssh_real = true;
                if (strstr(bargv[i + 1], "/.aws")) saw_aws = true;
            }
        }
        assert(saw_dwp && saw_net && saw_tmpdir);
        assert(saw_hooks && saw_cfg && saw_head && saw_objs);
        assert(saw_pa && saw_cx && saw_ag);
        assert(saw_ssh && saw_ssh_real && saw_aws && saw_auth && saw_netrc && saw_netrc_real);

        /* Verify die_with_parent=false omits --die-with-parent */
        argc_bg = coding_sandbox_build_bwrap_argv(
            lp, false, "/bin/sh", "-c", "echo hi", bargv, CODING_SANDBOX_BWRAP_ARGV_CAP);
        for (size_t i = 0; i < argc_bg; i++) {
            assert(strcmp(bargv[i], "--die-with-parent") != 0);
        }

        /* 36a2. Fail-closed argv builder: a fully saturated plan (all mask dirs,
         * mask files and 64 ro-paths) still builds successfully within the fixed
         * CODING_SANDBOX_BWRAP_ARGV_CAP budget; a plan exceeding the budget must
         * fail (argc == 0) instead of silently dropping masks/protected binds. */
        coding_sandbox_launch_plan_t* sat =
            (coding_sandbox_launch_plan_t*)calloc(1, sizeof(*sat));
        assert(sat != NULL);
        assert(coding_sandbox_plan_prepare(sb_ws, NULL, 0, NULL, AI_SANDBOX_WORKSPACE_WRITE,
                                           false, sat, perr, sizeof(perr)) == 0);
        for (size_t i = 0; i < CODING_SANDBOX_MAX_MASK_DIRS; i++) {
            snprintf(sat->mask_dirs[i], PATH_MAX, "/tmp/pico-sat-dir-%zu", i);
        }
        sat->mask_dir_count = CODING_SANDBOX_MAX_MASK_DIRS;
        for (size_t i = 0; i < CODING_SANDBOX_MAX_MASK_FILES; i++) {
            snprintf(sat->mask_files[i], PATH_MAX, "/tmp/pico-sat-file-%zu", i);
        }
        sat->mask_file_count = CODING_SANDBOX_MAX_MASK_FILES;
        for (size_t i = 0; i < 64; i++) {
            snprintf(sat->ro_paths[i], PATH_MAX, "/tmp/pico-sat-ro-%zu", i);
        }
        sat->ro_count = 64;
        size_t sat_argc = coding_sandbox_build_bwrap_argv(
            sat, true, "/bin/sh", "-c", "echo hi", bargv, CODING_SANDBOX_BWRAP_ARGV_CAP);
        assert(sat_argc > 0);
        /* One slot short of the saturated plan must fail closed, never truncate */
        assert(coding_sandbox_build_bwrap_argv(
                   sat, true, "/bin/sh", "-c", "echo hi", bargv, sat_argc - 1) == 0);
        free(sat);

        /* 36b. Strict mode refuses unsandboxed direct backend */
        setenv("PICO_AGENT_SANDBOX_BACKEND", "direct", 1);
        setenv("PICO_AGENT_SANDBOX_STRICT", "1", 1);
        assert(coding_sandbox_plan_prepare(
                   sb_ws, NULL, 0, NULL, AI_SANDBOX_WORKSPACE_WRITE, false, lp, perr, sizeof(perr)) != 0);
        assert(strcmp(lp->backend_name, "unavailable") == 0);
        unsetenv("PICO_AGENT_SANDBOX_BACKEND");
        unsetenv("PICO_AGENT_SANDBOX_STRICT");
        free(lp);

        /* 36c. Path write protection for .pico-agent/.codex/.agents */
        char rp_out[PATH_MAX], rp_err[256];
        assert(coding_resolve_path_ex(sb_ws, NULL, 0, ".pico-agent/config.toml", true, false, false, rp_out, sizeof(rp_out), rp_err, sizeof(rp_err)) != 0);
        assert(coding_resolve_path_ex(sb_ws, NULL, 0, ".codex/config.toml", true, false, false, rp_out, sizeof(rp_out), rp_err, sizeof(rp_err)) != 0);
        assert(coding_resolve_path_ex(sb_ws, NULL, 0, ".agents/skills/a/SKILL.md", true, false, false, rp_out, sizeof(rp_out), rp_err, sizeof(rp_err)) != 0);
        assert(coding_resolve_path_ex(sb_ws, NULL, 0, ".pico-agent/config.toml", false, false, false, rp_out, sizeof(rp_out), rp_err, sizeof(rp_err)) == 0);
        assert(coding_resolve_path_ex(sb_ws, NULL, 0, ".pico-agent/config.toml", true, false, true, rp_out, sizeof(rp_out), rp_err, sizeof(rp_err)) == 0);

        /* 36d. Expanded secret env key detection */
        assert(coding_shell_env_is_secret_key("DATABASE_URL"));
        assert(coding_shell_env_is_secret_key("KUBECONFIG"));
        assert(coding_shell_env_is_secret_key("LD_PRELOAD"));
        assert(coding_shell_env_is_secret_key("SLACK_WEBHOOK"));
        assert(!coding_shell_env_is_secret_key("KEYMAP"));
        assert(!coding_shell_env_is_secret_key("PATH"));
        assert(!coding_shell_env_is_secret_key("SAFE_CUSTOM_VAR"));

        /* 36e. Nested wrapper ExecPolicy, git --ext-diff, sensitive path, and read-only tool parity */
        ai_exec_policy_rule_t r_np = {.action = AI_EXEC_RULE_FORBID};
        snprintf(r_np.prefix, sizeof(r_np.prefix), "npm publish");
        coding_exec_policy_set_rules(&r_np, 1);
        assert(coding_exec_policy_match_rule("bash -c \"env FOO=1 npm publish\"") == AI_EXEC_RULE_FORBID);
        {
            char long_cmd[700];
            size_t lp_len = (size_t)snprintf(long_cmd, sizeof(long_cmd), "/usr/bin/npm publish ");
            memset(long_cmd + lp_len, 'a', sizeof(long_cmd) - lp_len - 1);
            long_cmd[sizeof(long_cmd) - 1] = '\0';
            assert(coding_exec_policy_match_rule(long_cmd) == AI_EXEC_RULE_FORBID);
        }
        coding_exec_policy_clear_rules();

        coding_exec_policy_eval_t ev;
        csilk_json_t* a_ext = csilk_json_parse("{\"command\":\"git diff --ext-diff\"}");
        coding_exec_policy_evaluate("shell_exec", a_ext, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, NULL, &ev);
        assert(!ev.is_safe_readonly && ev.needs_approval);
        csilk_json_free(a_ext);

        csilk_json_t* a_ssh = csilk_json_parse("{\"command\":\"cat ~/.ssh/id_rsa\"}");
        coding_exec_policy_evaluate("shell_exec", a_ssh, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, NULL, &ev);
        assert(!ev.is_safe_readonly && ev.needs_approval);
        csilk_json_free(a_ssh);

        {
            static const char* const k_unsafe_ro[] = {
                "LD_PRELOAD=/tmp/a.so ls",
                "GIT_EXTERNAL_DIFF=/tmp/a.sh git diff",
                "PATH=/tmp/bin ls",
                "./ls",
                "/tmp/evil/git status",
                "git branch evil-branch",
            };
            for (size_t i = 0; i < sizeof(k_unsafe_ro) / sizeof(k_unsafe_ro[0]); i++) {
                csilk_json_t* a = csilk_json_object();
                csilk_json_add_string(a, "command", k_unsafe_ro[i]);
                coding_exec_policy_evaluate("shell_exec", a, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, NULL, &ev);
                assert(!ev.is_safe_readonly && ev.needs_approval);
                csilk_json_free(a);
            }
            static const char* const k_safe_ro[] = {
                "git branch",
                "git branch --show-current",
                "git branch -a",
                "git branch --list",
            };
            for (size_t i = 0; i < sizeof(k_safe_ro) / sizeof(k_safe_ro[0]); i++) {
                csilk_json_t* a = csilk_json_object();
                csilk_json_add_string(a, "command", k_safe_ro[i]);
                coding_exec_policy_evaluate("shell_exec", a, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, NULL, &ev);
                assert(ev.is_safe_readonly && !ev.needs_approval);
                csilk_json_free(a);
            }
        }

        coding_exec_policy_evaluate("list_memories", NULL, AI_SANDBOX_READ_ONLY, AI_APPROVAL_ON_REQUEST, NULL, &ev);
        assert(ev.is_safe_readonly && !ev.needs_approval);
        coding_exec_policy_evaluate("send_input", NULL, AI_SANDBOX_READ_ONLY, AI_APPROVAL_ON_REQUEST, NULL, &ev);
        assert(ev.is_safe_readonly && !ev.needs_approval);
        coding_exec_policy_evaluate("wait", NULL, AI_SANDBOX_READ_ONLY, AI_APPROVAL_ON_REQUEST, NULL, &ev);
        assert(ev.is_safe_readonly && !ev.needs_approval);

        /* 36f. CLI sandbox --status --json and requirements enforcement */
        if (access("./build/pico-agent", X_OK) == 0) {
            char req_path[512];
            snprintf(req_path, sizeof(req_path), "%s/requirements.toml", sb_root);
            FILE* rfp = fopen(req_path, "wb");
            assert(rfp != NULL);
            fprintf(rfp, "allowed_sandbox_modes = [\"read-only\"]\n");
            fclose(rfp);

            char cli_cmd[2048];
            snprintf(cli_cmd, sizeof(cli_cmd), "./build/pico-agent sandbox --status --json -C '%s' | grep -q bwrap_unshare_ipc", sb_ws);
            assert(system(cli_cmd) == 0);
            snprintf(cli_cmd, sizeof(cli_cmd), "PICO_AGENT_REQUIREMENTS_FILE='%s' ./build/pico-agent sandbox -C '%s' -s danger-full-access -- echo hi >/dev/null 2>&1", req_path, sb_ws);
            assert(system(cli_cmd) != 0);
        }

        if (orig_home) {
            setenv("HOME", orig_home, 1);
            free(orig_home);
        } else {
            unsetenv("HOME");
        }
        if (orig_pico) {
            setenv("PICO_AGENT_HOME", orig_pico, 1);
            free(orig_pico);
        } else {
            unsetenv("PICO_AGENT_HOME");
        }
        char sb_rm[600];
        snprintf(sb_rm, sizeof(sb_rm), "rm -rf '%s'", sb_root);
        int ign_sb = system(sb_rm);
        (void)ign_sb;
        printf("[PASS] sandbox hardening (launch plan, bwrap masks, agent config RO, secret env, ExecPolicy, CLI)\n");
    }

    unsetenv("PICO_AGENT_HOME");

    char hcleanup[600];
    snprintf(hcleanup, sizeof(hcleanup), "rm -rf %s", fake_home);
    int ignored_h = system(hcleanup);
    (void)ignored_h;

    ai_approval_session_cache_free(&cache);
    ai_tool_context_free(ctx);

    /* Cleanup temp workspace */
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", ws);
    int ignored = system(cmd);
    (void)ignored;

    printf("ALL test_coding_core assertions PASSED (bwrap_available=%s)\n",
           coding_bwrap_available() ? "true" : "false");
    return 0;
}
