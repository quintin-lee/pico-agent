#include "services/ai/coding/lsp/coding_lsp.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "cli/config/coding_config.h"
#include "cli/config/coding_config_priv.h"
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

static void
test_phase2_config_and_trust(const char* ws)
{
    assert(pico_cfg_is_known_config_key("lsp"));

    const char* cfg_json =
        "{"
        "  \"features\": {\"lsp\": true},"
        "  \"lsp\": {"
        "    \"timeout_ms\": 3500,"
        "    \"idle_ttl_sec\": 120,"
        "    \"max_servers\": 2,"
        "    \"auto_diagnostics\": true,"
        "    \"servers\": {"
        "      \"python\": {\"command\": \"python3\", \"args\": [\"-m\", \"pylsp\"]}"
        "    }"
        "  }"
        "}";
    csilk_json_t* obj = csilk_json_parse(cfg_json);
    assert(obj != NULL);
    char err[256] = {0};
    assert(pico_cfg_validate_config_layer_strict(obj, "test.json", err, sizeof(err)) == 0);

    pico_coding_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    pico_cfg_apply_json_layer(obj, &cfg, false, false, PICO_CFG_ORIGIN_USER);
    assert(cfg.has_lsp_enabled && cfg.lsp_enabled);
    assert(cfg.lsp_timeout_ms == 3500);
    assert(cfg.lsp_idle_ttl_sec == 120);
    assert(cfg.lsp_max_servers == 2);
    assert(cfg.has_lsp_auto_diagnostics && cfg.lsp_auto_diagnostics);
    assert(cfg.lsp_server_count == 1);
    assert(strcmp(cfg.lsp_servers[0].command, "python3") == 0);
    csilk_json_free(obj);

    /* Untrusted workspace must block custom LSP executable commands (RCE guard). */
    csilk_json_t* evil = csilk_json_parse(
        "{\"lsp\":{\"servers\":{\"c\":{\"command\":\"/tmp/pwn\",\"args\":[\"--evil\"]}}}}");
    assert(evil != NULL);
    pico_coding_config_t ucfg;
    memset(&ucfg, 0, sizeof(ucfg));
    pico_cfg_apply_json_layer(evil, &ucfg, true, false, PICO_CFG_ORIGIN_WORKSPACE);
    assert(ucfg.workspace_trust_restricted);
    assert(ucfg.lsp_custom_commands_restricted);
    assert(ucfg.lsp_server_count == 1 && ucfg.lsp_servers[0].command[0] == '\0');
    pico_coding_config_apply_lsp_runtime(&ucfg);
    coding_lsp_runtime_cfg_t rt;
    coding_lsp_get_runtime_config(&rt);
    assert(!rt.allow_custom_commands);
    csilk_json_free(evil);

    /* Doctor workspace detection reports compile_commands.json accurately */
    char cc_ws[PATH_MAX];
    snprintf(cc_ws, sizeof(cc_ws), "%s/cc_detect", ws);
    assert(mkdir(cc_ws, 0755) == 0);
    char cm[PATH_MAX + 32];
    snprintf(cm, sizeof(cm), "%s/CMakeLists.txt", cc_ws);
    write_text(cm, "cmake_minimum_required(VERSION 3.16)\n");
    csilk_json_t* d1 = coding_lsp_detect_workspace(cc_ws);
    assert(d1 != NULL);
    assert(csilk_json_bool_value(csilk_json_get(d1, "c_project_detected")) == true);
    assert(csilk_json_bool_value(csilk_json_get(d1, "compile_commands_found")) == false);
    assert(csilk_json_get_string(d1, "hint") != NULL);
    csilk_json_free(d1);

    char cc[PATH_MAX + 32];
    snprintf(cc, sizeof(cc), "%s/compile_commands.json", cc_ws);
    write_text(cc, "[]\n");
    csilk_json_t* d2 = coding_lsp_detect_workspace(cc_ws);
    assert(csilk_json_bool_value(csilk_json_get(d2, "compile_commands_found")) == true);
    csilk_json_free(d2);

    printf("[PASS] test_phase2_config_and_trust\n");
}

static void
test_phase2_patch_diags_subagent_prompt(const char* ws)
{
    /* Subagent definitions include lsp_query */
    coding_subagent_def_t def;
    assert(coding_subagent_find_def(ws, "explorer", &def));
    assert(strstr(def.tools, "lsp_query") != NULL);
    assert(coding_subagent_find_def(ws, "reviewer", &def));
    assert(strstr(def.tools, "lsp_query") != NULL);

    /* Workspace prompt mentions lsp_query */
    char* prompt = coding_build_workspace_prompt(ws, AI_SANDBOX_READ_ONLY, AI_APPROVAL_NEVER);
    assert(prompt && strstr(prompt, "lsp_query") != NULL);
    free(prompt);

    /* Closed-loop apply_patch post-edit diagnostics */
    char fpath[PATH_MAX];
    snprintf(fpath, sizeof(fpath), "%s/patch_diag.c", ws);
    write_text(fpath, "int ok_fn(void) {\n    return 0;\n}\n");

    configure_mock_lsp("clangd", "normal", 5000);
    ai_tool_context_t* ctx = ai_tool_context_create(NULL, 1, 1, "test-lsp-patch");
    snprintf(ctx->workspace_root, sizeof(ctx->workspace_root), "%s", ws);
    ctx->sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;
    ctx->approval_policy = AI_APPROVAL_NEVER;
    ctx->permissions = AI_PERM_READ | AI_PERM_WRITE;

    /* Warm up mock LSP */
    char* r = ai_tool_dispatch(ctx, "lsp_query", "{\"action\":\"symbols\",\"path\":\"patch_diag.c\"}");
    assert(r && strstr(r, "\"available\":true") != NULL);
    free(r);

    /* Introduce LSP_ERR via apply_patch */
    r = ai_tool_dispatch(ctx, "apply_patch",
        "{\"path\":\"patch_diag.c\",\"old_text\":\"return 0;\",\"new_text\":\"return 0; /* LSP_ERR: missing semicolon */\"}");
    assert(r && strstr(r, "\"ok\":true") != NULL);
    assert(strstr(r, "lsp_diagnostics") != NULL);
    assert(strstr(r, "missing semicolon") != NULL);
    free(r);

    /* Fix LSP_ERR via apply_patch -> lsp_diagnostics omitted */
    r = ai_tool_dispatch(ctx, "apply_patch",
        "{\"path\":\"patch_diag.c\",\"old_text\":\"return 0; /* LSP_ERR: missing semicolon */\",\"new_text\":\"return 0;\"}");
    assert(r && strstr(r, "\"ok\":true") != NULL);
    assert(strstr(r, "lsp_diagnostics") == NULL);
    free(r);

    ai_tool_context_free(ctx);
    coding_lsp_pool_shutdown();
    printf("[PASS] test_phase2_patch_diags_subagent_prompt\n");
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
    test_phase2_config_and_trust(ws);
    test_phase2_patch_diags_subagent_prompt(ws);

    coding_lsp_pool_shutdown();
    char cmd[PATH_MAX + 32];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", ws);
    (void)system(cmd);
    printf("ALL test_lsp CHECKS PASSED.\n");
    return 0;
}
