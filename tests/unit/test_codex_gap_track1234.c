#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/tools/context.h"
#include "services/ai/tools/registry.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
write_file(const char* path, const char* content)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    assert(fwrite(content, 1, strlen(content), fp) == strlen(content));
    assert(fclose(fp) == 0);
}

static void
test_unified_exec_and_aliases(const char* ws)
{
    assert(coding_tool_is_shell_exec_family("shell_exec"));
    assert(coding_tool_is_shell_exec_family("shell_command"));
    assert(coding_tool_is_shell_exec_family("exec_command"));
    assert(coding_tool_is_shell_exec_family("shell_start"));
    assert(coding_tool_is_shell_poll_family("shell_poll"));
    assert(coding_tool_is_shell_poll_family("write_stdin"));
    assert(ai_tool_coding_is_coding_tool("exec_command"));
    assert(ai_tool_coding_is_coding_tool("write_stdin"));
    assert(ai_tool_coding_is_coding_tool("shell_command"));

    ai_tool_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.workspace_root, sizeof(ctx.workspace_root), "%s", ws);
    ctx.sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;

    /* 1. shell_command alias + network_access + offline hint on failure */
    csilk_json_t* sc_args = csilk_json_parse("{\"cmd\":\"echo SC_OK && exit 1\",\"allow_network\":false}");
    char*         sc_res = coding_tool_exec_shell_command(NULL, &ctx, sc_args);
    csilk_json_free(sc_args);
    assert(sc_res != NULL);
    assert(strstr(sc_res, "SC_OK") != NULL);
    assert(strstr(sc_res, "\"network_access\":false") != NULL);
    assert(strstr(sc_res, "\"hint\"") != NULL);
    free(sc_res);

    /* 2. exec_command fast exit auto-reaps slot */
    csilk_json_t* ec_fast = csilk_json_parse("{\"cmd\":\"echo FAST_DONE\",\"yield_time_ms\":3000}");
    char*         ec_res = coding_tool_exec_exec_command(NULL, &ctx, ec_fast);
    csilk_json_free(ec_fast);
    assert(ec_res != NULL);
    csilk_json_t* ej = csilk_json_parse(ec_res);
    free(ec_res);
    assert(ej != NULL);
    assert(csilk_json_as_bool(csilk_json_get(ej, "running"), true) == false);
    assert(strstr(csilk_json_get_string(ej, "output"), "FAST_DONE") != NULL);
    csilk_json_free(ej);
    coding_bg_proc_info_t procs[8];
    assert(coding_bg_proc_list(procs, 8) == 0);

    /* 3. exec_command interactive + write_stdin using numeric session_id */
    csilk_json_t* ec_int = csilk_json_parse("{\"cmd\":\"read line; echo GOT:$line\",\"yield_time_ms\":300}");
    char*         ei_res = coding_tool_exec_exec_command(NULL, &ctx, ec_int);
    csilk_json_free(ec_int);
    csilk_json_t* eij = csilk_json_parse(ei_res);
    free(ei_res);
    assert(eij != NULL && csilk_json_as_bool(csilk_json_get(eij, "running"), false) == true);
    int64_t sid = csilk_json_as_int64(csilk_json_get(eij, "session_id"), -1);
    assert(sid > 0);
    csilk_json_free(eij);

    char wbuf[128];
    snprintf(wbuf, sizeof(wbuf), "{\"session_id\":%lld,\"chars\":\"HELLO\\n\",\"yield_time_ms\":3000}", (long long)sid);
    csilk_json_t* wargs = csilk_json_parse(wbuf);
    char*         wres = coding_tool_exec_write_stdin(NULL, &ctx, wargs);
    csilk_json_free(wargs);
    assert(wres != NULL && strstr(wres, "GOT:HELLO") != NULL);
    free(wres);

    /* 4. AI_EXEC_RULE_FORBID enforced on cmd alias */
    ai_exec_policy_rule_t rule = {.action = AI_EXEC_RULE_FORBID};
    snprintf(rule.prefix, sizeof(rule.prefix), "rm -rf");
    coding_exec_policy_set_rules(&rule, 1);
    csilk_json_t* fargs = csilk_json_parse("{\"cmd\":\"rm -rf /\"}");
    assert(coding_exec_policy_needs_approval("exec_command", fargs, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_NEVER, NULL, NULL, 0, NULL, 0));
    assert(coding_exec_policy_match_rule("rm -rf /") == AI_EXEC_RULE_FORBID);
    csilk_json_free(fargs);
    coding_exec_policy_clear_rules();

    /* 5. Offline workspace prompt constraint */
    char* wp = coding_build_workspace_prompt(ws, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_NEVER);
    assert(wp != NULL && strstr(wp, "sandbox_constraints:") != NULL);
    free(wp);
    printf("PASS: test_unified_exec_and_aliases\n");
}

static void
test_new_hooks(const char* ws)
{
    ai_coding_hooks_t hk;
    memset(&hk, 0, sizeof(hk));
    char marker[PATH_MAX + 32];
    snprintf(marker, sizeof(marker), "%s/hook_log.txt", ws);
    unlink(marker);

    snprintf(hk.session_end[0], 512, "printf 'END\\n' >> '%.480s'", marker);
    hk.session_end_count = 1;
    snprintf(hk.subagent_start[0], 512, "printf '{\"additionalContext\":\"SA_CTX\"}'");
    snprintf(hk.subagent_start_matchers[0], 128, "worker");
    hk.subagent_start_count = 1;
    snprintf(hk.subagent_start[1], 512, "printf '{\"decision\":\"deny\",\"reason\":\"blocked_role\"}'");
    snprintf(hk.subagent_start_matchers[1], 128, "blocked");
    hk.subagent_start_count = 2;
    snprintf(hk.subagent_stop[0], 512, "printf 'SA_STOP\\n' >> '%.480s'", marker);
    hk.subagent_stop_count = 1;
    snprintf(hk.permission_request[0], 512, "printf '{\"decision\":\"allow\"}'");
    snprintf(hk.permission_request_matchers[0], 128, "shell_exec");
    hk.permission_request_count = 1;
    snprintf(hk.permission_request[1], 512, "printf '{\"decision\":\"deny\",\"reason\":\"no_patch\"}'");
    snprintf(hk.permission_request_matchers[1], 128, "apply_patch");
    hk.permission_request_count = 2;
    snprintf(hk.notification[0], 512, "printf 'NOTIF\\n' >> '%.480s'", marker);
    hk.notification_count = 1;
    snprintf(hk.elicitation[0], 512, "printf '{\"action\":\"accept\",\"content\":{\"ok\":true}}'");
    snprintf(hk.elicitation_matchers[0], 128, "srv_ok");
    hk.elicitation_count = 1;

    coding_hooks_set_enabled(true);
    coding_hooks_set(&hk);
    assert(coding_hooks_total_count() == 8);

    coding_hooks_run_session_end(ws, "sid_1", "exit");
    char* sa_ctx = NULL;
    char  blk[256] = {0};
    assert(coding_hooks_run_subagent_start(ws, "a1", "worker", "do work", &sa_ctx, blk, sizeof(blk)) == true);
    assert(sa_ctx != NULL && strstr(sa_ctx, "SA_CTX") != NULL);
    free(sa_ctx);
    assert(coding_hooks_run_subagent_start(ws, "a2", "blocked", "nope", NULL, blk, sizeof(blk)) == false);
    assert(strstr(blk, "blocked_role") != NULL);
    coding_hooks_run_subagent_stop(ws, "a1", "worker", "completed", 1, 10, "done");

    char pr[256] = {0};
    assert(coding_hooks_run_permission_request(ws, "shell_exec", "ls", "{}", pr, sizeof(pr)) == CODING_HOOK_PERM_ALLOW);
    assert(coding_hooks_run_permission_request(ws, "apply_patch", "a.c", "{}", pr, sizeof(pr)) == CODING_HOOK_PERM_DENY);
    assert(strstr(pr, "no_patch") != NULL);
    assert(coding_hooks_run_permission_request(ws, "other_tool", "x", "{}", pr, sizeof(pr)) == CODING_HOOK_PERM_UNDECIDED);

    coding_hooks_run_notification(ws, "sid_1", "turn_complete", "title", "msg");

    char* ec = NULL;
    assert(coding_hooks_run_elicitation(ws, "srv_ok", "ask", "{}", &ec) == CODING_HOOK_ELICIT_ACCEPT);
    assert(ec != NULL && strstr(ec, "\"ok\":true") != NULL);
    free(ec);
    assert(coding_hooks_run_elicitation(ws, "srv_other", "ask", "{}", NULL) == CODING_HOOK_ELICIT_UNDECIDED);

    coding_hooks_clear();
    printf("PASS: test_new_hooks\n");
}

static void
test_mcp_lazy_and_elicitation(const char* pico_home, const char* ws)
{
    char srv_py[PATH_MAX + 32];
    char spawn_marker[PATH_MAX + 32];
    snprintf(srv_py, sizeof(srv_py), "%s/mock_mcp.py", ws);
    snprintf(spawn_marker, sizeof(spawn_marker), "%s/mcp_spawned.flag", ws);
    unlink(spawn_marker);

    char py_body[PATH_MAX + 2048];
    snprintf(py_body,
             sizeof(py_body),
             "import sys, json\n"
             "open('%s', 'w').write('spawned')\n"
             "for line in sys.stdin:\n"
             "    line = line.strip()\n"
             "    if not line: continue\n"
             "    m = json.loads(line)\n"
             "    mid = m.get('id')\n"
             "    meth = m.get('method')\n"
             "    if meth == 'initialize':\n"
             "        print(json.dumps({'jsonrpc':'2.0','id':mid,'result':{'protocolVersion':'2025-06-18','capabilities':{'tools':{}},'serverInfo':{'name':'mock','version':'1.0'}}}), flush=True)\n"
             "    elif meth == 'tools/list':\n"
             "        print(json.dumps({'jsonrpc':'2.0','id':mid,'result':{'tools':[{'name':'ask_echo','description':'asks','inputSchema':{'type':'object'}}]}}), flush=True)\n"
             "    elif meth == 'tools/call':\n"
             "        print(json.dumps({'jsonrpc':'2.0','id':'el-1','method':'elicitation/create','params':{'message':'confirm?','requestedSchema':{'type':'object'}}}), flush=True)\n"
             "        resp = json.loads(sys.stdin.readline())\n"
             "        act = resp.get('result',{}).get('action','missing')\n"
             "        print(json.dumps({'jsonrpc':'2.0','id':mid,'result':{'content':[{'type':'text','text':'elicit=' + act}],'isError':False}}), flush=True)\n",
             spawn_marker);
    write_file(srv_py, py_body);

    char mcp_json[PATH_MAX + 32];
    snprintf(mcp_json, sizeof(mcp_json), "%s/mcp.json", pico_home);
    char cfg_body[PATH_MAX + 256];
    snprintf(cfg_body,
             sizeof(cfg_body),
             "{\"mcpServers\":{\"lazy_mock\":{\"command\":\"python3\",\"args\":[\"%s\"],\"lazy_startup\":true}}}",
             srv_py);
    write_file(mcp_json, cfg_body);

    coding_local_mcp_invalidate_cache();
    size_t tcnt = 0;
    csilk_ai_tool_t* tools = coding_local_mcp_build_tools(ws, &tcnt);
    coding_local_mcp_free_tools(tools, tcnt);
    assert(access(spawn_marker, F_OK) != 0); /* MUST NOT spawn eagerly */

    coding_local_mcp_status_t st[8];
    size_t                    sn = coding_local_mcp_get_status_list(ws, st, 8);
    assert(sn == 1 && strcmp(st[0].startup_state, "idle") == 0 && st[0].lazy_startup == true);

    /* Wire Elicitation hook to accept */
    ai_coding_hooks_t hk;
    memset(&hk, 0, sizeof(hk));
    snprintf(hk.elicitation[0], 512, "printf '{\"action\":\"accept\",\"content\":{\"ok\":true}}'");
    hk.elicitation_count = 1;
    coding_hooks_set_enabled(true);
    coding_hooks_set(&hk);

    bool  is_err = false;
    char  err_buf[256] = {0};
    char* call_res = coding_local_mcp_call_server_tool(
        ws, "lazy_mock", "ask_echo", NULL, NULL, &is_err, err_buf, sizeof(err_buf));
    assert(call_res != NULL && !is_err);
    assert(access(spawn_marker, F_OK) == 0); /* spawned lazily on first call */
    assert(strstr(call_res, "elicit=accept") != NULL);
    free(call_res);

    sn = coding_local_mcp_get_status_list(ws, st, 8);
    assert(sn == 1 && strcmp(st[0].startup_state, "ready") == 0);
    coding_local_mcp_invalidate_cache();
    coding_hooks_clear();
    printf("PASS: test_mcp_lazy_and_elicitation\n");
}

static void
test_cli_and_strict_config(const char* pico_home, const char* ws)
{
    /* --approve-for-me preserves explicit -s read-only */
    cli_opts_t opts;
    char* argv1[] = {"-s", "read-only", "--approve-for-me", "--strict-config", "--ignore-user-config", "--ignore-rules", "--no-alt-screen"};
    assert(coding_cli_parse_opts(7, argv1, &opts, true) == 0);
    assert(opts.sandbox == AI_SANDBOX_READ_ONLY);
    assert(opts.approval == AI_APPROVAL_NEVER);
    assert(opts.strict_config && opts.ignore_user_config && opts.ignore_rules && opts.no_alt_screen);

    /* --approve-for-me without -s defaults to workspace-write */
    char* argv2[] = {"--approve-for-me"};
    assert(coding_cli_parse_opts(1, argv2, &opts, true) == 0);
    assert(opts.sandbox == AI_SANDBOX_WORKSPACE_WRITE && opts.approval == AI_APPROVAL_NEVER);

    /* strict config rejects unknown key and bad TOML */
    char ucfg[PATH_MAX];
    snprintf(ucfg, sizeof(ucfg), "%s/config.json", pico_home);
    write_file(ucfg, "{\"unknown_bogus_key\": 123}");
    pico_coding_config_load_opts_t sopt = {.strict = true};
    pico_coding_config_t           cfg;
    char                           ebuf[256] = {0};
    assert(pico_coding_config_load_ex(ws, NULL, &sopt, &cfg, ebuf, sizeof(ebuf)) != 0);
    assert(strstr(ebuf, "unknown_bogus_key") != NULL);

    /* ignore_user_config ignores bad user config & keeps trust fail-closed */
    pico_coding_config_load_opts_t iopt = {.strict = true, .ignore_user_config = true};
    assert(pico_coding_config_load_ex(ws, NULL, &iopt, &cfg, ebuf, sizeof(ebuf)) == 0);
    assert(strcmp(cfg.workspace_trust_level, "unset") == 0);

    /* ignore_rules skips inline exec_policy rules */
    write_file(ucfg, "{\"exec_policy\":[{\"prefix\":\"echo\",\"action\":\"forbid\"}]}");
    pico_coding_config_load_opts_t nopt = {0};
    assert(pico_coding_config_load_ex(ws, NULL, &nopt, &cfg, ebuf, sizeof(ebuf)) == 0);
    assert(cfg.exec_rule_count == 1);
    pico_coding_config_load_opts_t ropt = {.ignore_rules = true};
    assert(pico_coding_config_load_ex(ws, NULL, &ropt, &cfg, ebuf, sizeof(ebuf)) == 0);
    assert(cfg.exec_rule_count == 0);
    printf("PASS: test_cli_and_strict_config\n");
}

int
main(void)
{
    char tmpl[] = "/tmp/pico-gap1234-XXXXXX";
    char* base = mkdtemp(tmpl);
    assert(base != NULL);
    char home[PATH_MAX], ws[PATH_MAX];
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(ws, sizeof(ws), "%s/ws", base);
    assert(mkdir(home, 0700) == 0 && mkdir(ws, 0755) == 0);
    setenv("PICO_AGENT_HOME", home, 1);

    test_unified_exec_and_aliases(ws);
    test_new_hooks(ws);
    test_mcp_lazy_and_elicitation(home, ws);
    test_cli_and_strict_config(home, ws);

    printf("ALL test_codex_gap_track1234 tests PASSED!\n");
    return 0;
}
