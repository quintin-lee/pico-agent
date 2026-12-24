#include "services/ai/coding/lsp/coding_lsp.h"
#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/policy/permission.h"
#include "services/ai/policy/risk.h"
#include "services/ai/tools/context.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/registry.h"

#include <assert.h>
#include <limits.h>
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
    size_t n = strlen(content);
    assert(fwrite(content, 1, n, fp) == n);
    fclose(fp);
}

static void
get_mock_script_path(char* out, size_t cap)
{
    char cwd[PATH_MAX];
    assert(getcwd(cwd, sizeof(cwd)) != NULL);
    assert(snprintf(out, cap, "%s/tests/common/mock_lsp_server.py", cwd) < (int)cap);
    assert(access(out, R_OK) == 0);
}

static void
configure_mock_lsp(const char* lang, const char* mode, int timeout_ms)
{
    char script[PATH_MAX];
    get_mock_script_path(script, sizeof(script));
    coding_lsp_runtime_cfg_t cfg;
    coding_lsp_runtime_cfg_default(&cfg);
    cfg.enabled = true;
    cfg.timeout_ms = timeout_ms;
    cfg.sandbox_enabled = false;
    cfg.server_count = 1;
    snprintf(cfg.servers[0].language, sizeof(cfg.servers[0].language), "%s", lang);
    snprintf(cfg.servers[0].command, sizeof(cfg.servers[0].command), "python3");
    snprintf(cfg.servers[0].args[0], sizeof(cfg.servers[0].args[0]), "%.255s", script);
    cfg.servers[0].arg_count = 1;
    if (mode && mode[0]) {
        snprintf(cfg.servers[0].args[1], sizeof(cfg.servers[0].args[1]), "--mode=%s", mode);
        cfg.servers[0].arg_count = 2;
    }
    coding_lsp_set_runtime_config(&cfg);
}

static void
test_uri_and_utf16_col(const char* ws)
{
    char uri[PATH_MAX + 64];
    char back[PATH_MAX];
    assert(coding_lsp_path_to_uri("/tmp/my dir/a%b.c", uri, sizeof(uri)) == 0);
    assert(strstr(uri, "file:///tmp/my%20dir/a%25b.c") != NULL);
    assert(coding_lsp_uri_to_path(uri, back, sizeof(back)) == 0);
    assert(strcmp(back, "/tmp/my dir/a%b.c") == 0);

    char fpath[PATH_MAX];
    snprintf(fpath, sizeof(fpath), "%s/utf16.c", ws);
    write_text(fpath, "/* \xE4\xB8\xAD\xE6\x96\x87 */ int target_sym = 1;\n");
    int col = -1;
    assert(coding_lsp_resolve_utf16_col(fpath, 1, 0, "target_sym", &col) == 0);
    // prefix is 3 + 2 CJK BMP chars (2) + 8 = 13 UTF-16 units
    assert(col == 13);
    printf("[PASS] test_uri_and_utf16_col\n");
}

static void
test_policy_and_security(const char* ws)
{
    assert(ai_tool_coding_is_coding_tool("lsp_query"));
    assert(ai_permission_get_level("lsp_query") == AI_PERM_READ);
    assert(ai_risk_assess("lsp_query", NULL) == AI_RISK_READ_ONLY);
    const ai_tool_t* t = ai_tool_find("lsp_query");
    assert(t != NULL && t->is_coding_tool && !t->is_mutation && t->parallel_safe);

    coding_exec_policy_eval_t ev;
    coding_exec_policy_evaluate(
        "lsp_query", NULL, AI_SANDBOX_READ_ONLY, AI_APPROVAL_ON_REQUEST, NULL, &ev);
    assert(ev.is_safe_readonly && !ev.needs_approval);

    ai_tool_context_t* ctx = ai_tool_context_create(NULL, 1, 1, "test-lsp-sec");
    snprintf(ctx->workspace_root, sizeof(ctx->workspace_root), "%s", ws);
    ctx->sandbox_mode = AI_SANDBOX_READ_ONLY;
    ctx->approval_policy = AI_APPROVAL_NEVER;
    ctx->permissions = AI_PERM_READ | AI_PERM_WRITE;

    char* r = ai_tool_dispatch(ctx, "lsp_query", "{\"action\":\"definition\",\"path\":\"../../etc/passwd\",\"line\":1}");
    assert(r && strstr(r, "error") != NULL);
    free(r);
    ai_tool_context_free(ctx);
    printf("[PASS] test_policy_and_security\n");
}

static void
test_mock_lsp_actions_and_pool(const char* ws)
{
    char fpath[PATH_MAX];
    snprintf(fpath, sizeof(fpath), "%s/main.c", ws);
    write_text(fpath,
               "int caller_fn(void) {\n"
               "    return target_fn(42);\n"
               "}\n"
               "int target_fn(int x) {\n"
               "    /* LSP_ERR: mock diagnostic */\n"
               "    return callee_fn(x);\n"
               "}\n");

    configure_mock_lsp("clangd", "normal", 5000);
    ai_tool_context_t* ctx = ai_tool_context_create(NULL, 1, 1, "test-lsp-e2e");
    snprintf(ctx->workspace_root, sizeof(ctx->workspace_root), "%s", ws);
    ctx->sandbox_mode = AI_SANDBOX_READ_ONLY;
    ctx->approval_policy = AI_APPROVAL_NEVER;
    ctx->permissions = AI_PERM_READ | AI_PERM_WRITE;

    /* definition (also exercises interleaved $/progress + workspace/configuration!) */
    char* r = ai_tool_dispatch(ctx, "lsp_query",
        "{\"action\":\"definition\",\"path\":\"main.c\",\"line\":2,\"symbol\":\"target_fn\"}");
    assert(r && strstr(r, "\"available\":true") != NULL);
    csilk_json_t* j = csilk_json_parse(r);
    assert(j != NULL);
    const csilk_json_t* locs = csilk_json_get_array(j, "locations");
    assert(locs && csilk_json_array_size(locs) == 1);
    const csilk_json_t* l0 = csilk_json_array_get(locs, 0);
    assert(csilk_json_as_int64(csilk_json_get(l0, "line"), 0) == 2);
    assert(csilk_json_as_int64(csilk_json_get(l0, "col"), 0) == 12);
    assert(csilk_json_get_string(l0, "snippet") != NULL);
    csilk_json_free(j);
    free(r);

    /* hover twice -> same mock PID confirms pool reuse */
    r = ai_tool_dispatch(ctx, "lsp_query", "{\"action\":\"hover\",\"path\":\"main.c\",\"line\":2,\"symbol\":\"target_fn\"}");
    j = csilk_json_parse(r);
    const char* hv1 = csilk_json_get_string(j, "hover");
    assert(hv1 && strstr(hv1, "pid=") != NULL);
    char pid1[64];
    snprintf(pid1, sizeof(pid1), "%s", strstr(hv1, "pid="));
    csilk_json_free(j);
    free(r);

    r = ai_tool_dispatch(ctx, "lsp_query", "{\"action\":\"hover\",\"path\":\"main.c\",\"line\":2,\"symbol\":\"target_fn\"}");
    j = csilk_json_parse(r);
    const char* hv2 = csilk_json_get_string(j, "hover");
    assert(hv2 && strstr(hv2, pid1) != NULL);
    csilk_json_free(j);
    free(r);

    /* references pagination + dedup (65 unique) + spill_path cleanup */
    r = ai_tool_dispatch(ctx, "lsp_query",
        "{\"action\":\"references\",\"path\":\"main.c\",\"line\":2,\"symbol\":\"target_fn\",\"max_results\":10}");
    j = csilk_json_parse(r);
    assert(csilk_json_as_int64(csilk_json_get(j, "total"), 0) == 65);
    assert(csilk_json_bool_value(csilk_json_get(j, "truncated")) == true);
    const char* spill = csilk_json_get_string(j, "spill_path");
    assert(spill && spill[0] && access(spill, R_OK) == 0);
    unlink(spill);
    csilk_json_free(j);
    free(r);

    /* symbols (document + workspace) */
    r = ai_tool_dispatch(ctx, "lsp_query", "{\"action\":\"symbols\",\"path\":\"main.c\"}");
    j = csilk_json_parse(r);
    assert(csilk_json_as_int64(csilk_json_get(j, "count"), 0) == 3);
    assert(strstr(r, "lsp_magic_symbol") != NULL);
    csilk_json_free(j);
    free(r);

    r = ai_tool_dispatch(ctx, "lsp_query", "{\"action\":\"symbols\",\"language\":\"c\",\"query\":\"foo\"}");
    assert(r && strstr(r, "ws_foo") != NULL);
    free(r);

    /* call_hierarchy incoming & outgoing */
    r = ai_tool_dispatch(ctx, "lsp_query",
        "{\"action\":\"call_hierarchy\",\"path\":\"main.c\",\"line\":4,\"symbol\":\"target_fn\",\"direction\":\"incoming\"}");
    assert(r && strstr(r, "caller_fn") != NULL);
    free(r);

    r = ai_tool_dispatch(ctx, "lsp_query",
        "{\"action\":\"call_hierarchy\",\"path\":\"main.c\",\"line\":4,\"symbol\":\"target_fn\",\"direction\":\"outgoing\"}");
    assert(r && strstr(r, "callee_fn") != NULL);
    free(r);

    /* diagnostics from didOpen publishDiagnostics */
    r = ai_tool_dispatch(ctx, "lsp_query", "{\"action\":\"diagnostics\",\"path\":\"main.c\"}");
    assert(r && strstr(r, "LSP_ERR: mock diagnostic") != NULL);
    free(r);

    /* unsupported extension -> graceful unavailable */
    char mdpath[PATH_MAX];
    snprintf(mdpath, sizeof(mdpath), "%s/README.md", ws);
    write_text(mdpath, "# doc\n");
    r = ai_tool_dispatch(ctx, "lsp_query", "{\"action\":\"symbols\",\"path\":\"README.md\"}");
    assert(r && strstr(r, "\"available\":false") != NULL && strstr(r, "fallback") != NULL);
    free(r);

    ai_tool_context_free(ctx);
    coding_lsp_pool_shutdown();
    printf("[PASS] test_mock_lsp_actions_and_pool\n");
}

static void
test_crash_backoff_and_cancel(const char* ws)
{
    char fpath[PATH_MAX];
    snprintf(fpath, sizeof(fpath), "%s/crash.c", ws);
    write_text(fpath, "int x;\n");

    configure_mock_lsp("clangd", "crash", 2000);
    ai_tool_context_t* ctx = ai_tool_context_create(NULL, 1, 1, "test-lsp-crash");
    snprintf(ctx->workspace_root, sizeof(ctx->workspace_root), "%s", ws);
    ctx->sandbox_mode = AI_SANDBOX_READ_ONLY;
    ctx->approval_policy = AI_APPROVAL_NEVER;
    ctx->permissions = AI_PERM_READ | AI_PERM_WRITE;

    char* r = ai_tool_dispatch(ctx, "lsp_query", "{\"action\":\"symbols\",\"path\":\"crash.c\"}");
    assert(r && strstr(r, "\"available\":false") != NULL);
    free(r);

    r = ai_tool_dispatch(ctx, "lsp_query", "{\"action\":\"symbols\",\"path\":\"crash.c\"}");
    assert(r && strstr(r, "backoff") != NULL);
    free(r);

    coding_lsp_pool_shutdown();

    /* cancel test with slow server */
    configure_mock_lsp("clangd", "slow", 4000);
    volatile bool cancel = true;
    ctx->cancel_token = &cancel;
    r = ai_tool_dispatch(ctx, "lsp_query", "{\"action\":\"symbols\",\"path\":\"crash.c\"}");
    assert(r && strstr(r, "\"available\":false") != NULL);
    free(r);

    ai_tool_context_free(ctx);
    coding_lsp_pool_shutdown();
    printf("[PASS] test_crash_backoff_and_cancel\n");
}

int
main(void)
{
    ai_tool_registry_init();

    char ws_tmpl[] = "/tmp/pico-test-lsp-XXXXXX";
    char* ws = mkdtemp(ws_tmpl);
    assert(ws != NULL);

    test_uri_and_utf16_col(ws);
    test_policy_and_security(ws);
    test_mock_lsp_actions_and_pool(ws);
    test_crash_backoff_and_cancel(ws);

    coding_lsp_pool_shutdown();
    char cmd[PATH_MAX + 32];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", ws);
    (void)system(cmd);
    printf("ALL test_lsp CHECKS PASSED.\n");
    return 0;
}
