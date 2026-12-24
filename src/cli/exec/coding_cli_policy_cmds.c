#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"
#include "cli/tui/coding_tui.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/model/vision.h"
#include "services/ai/policy/permission.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/web_search_tool.h"
#include "services/ai/ai_tools.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char*
exec_rule_action_str_cli(ai_exec_rule_action_t act)
{
    switch (act) {
    case AI_EXEC_RULE_ALLOW:
        return "allow";
    case AI_EXEC_RULE_PROMPT:
        return "prompt";
    case AI_EXEC_RULE_FORBID:
        return "forbid";
    default:
        return "none";
    }
}

int
pico_cli_run_execpolicy(int argc, char** argv)
{
    if (argc < 1 || strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0) {
        printf("Usage:\n"
               "  pico-agent execpolicy check [-C <dir>] [-s <sandbox>] [-a <approval>] "
               "[--allow-network] [--rules <file>]... [--rule <allow|prompt|forbid>:<prefix>]... [--json] -- <command...>\n"
               "  pico-agent execpolicy validate [-C <dir>] [--rules <file>]... [--json]\n");
        return argc < 1 ? 1 : 0;
    }
    if (strcmp(argv[0], "validate") == 0 || strcmp(argv[0], "test") == 0) {
        const char* cwd = ".";
        bool        json_out = false;
        const char* files[64];
        size_t      file_cnt = 0;
        for (int i = 1; i < argc; i++) {
            const char* a = argv[i];
            if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
                printf("Usage: pico-agent execpolicy validate [-C <dir>] [--rules <file>]... [--json]\n");
                return 0;
            } else if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if (strcmp(a, "--json") == 0) {
                json_out = true;
            } else if ((strcmp(a, "--rules") == 0 || strcmp(a, "--rules-file") == 0) && i + 1 < argc) {
                if (file_cnt < 64) files[file_cnt++] = argv[++i];
                else i++;
            }
        }
        char discovered[64][PATH_MAX];
        if (file_cnt == 0) {
            char ws_real[PATH_MAX];
            if (!realpath(cwd, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", cwd);
            char dirs[3][PATH_MAX + 32];
            size_t dcnt = 0;
            char ph[PATH_MAX];
            if (coding_cli_get_pico_home(ph, sizeof(ph))) {
                if (snprintf(dirs[dcnt], sizeof(dirs[0]), "%s/rules", ph) < (int)sizeof(dirs[0])) {
                    dcnt++;
                }
            }
            if (snprintf(dirs[dcnt], sizeof(dirs[0]), "%s/.codex/rules", ws_real) < (int)sizeof(dirs[0])) {
                dcnt++;
            }
            if (snprintf(dirs[dcnt], sizeof(dirs[0]), "%s/.pico-agent/rules", ws_real) < (int)sizeof(dirs[0])) {
                dcnt++;
            }
            for (size_t di = 0; di < dcnt && file_cnt < 64; di++) {
                DIR* dp = opendir(dirs[di]);
                if (!dp) continue;
                struct dirent* ent;
                while ((ent = readdir(dp)) != NULL && file_cnt < 64) {
                    size_t ln = strlen(ent->d_name);
                    if (ln > 6 && strcmp(ent->d_name + ln - 6, ".rules") == 0) {
                        if (snprintf(discovered[file_cnt], PATH_MAX, "%.3800s/%.255s", dirs[di], ent->d_name) < PATH_MAX) {
                            files[file_cnt] = discovered[file_cnt];
                            file_cnt++;
                        }
                    }
                }
                closedir(dp);
            }
        }
        size_t total_rules = 0, total_passed = 0, total_failed = 0;
        char   first_err[512] = {0};
        for (size_t fi = 0; fi < file_cnt; fi++) {
            size_t r = 0, p = 0, f = 0;
            char   eb[256] = {0};
            int    rc = coding_exec_policy_validate_rules_file(files[fi], &r, &p, &f, eb, sizeof(eb));
            total_rules += r;
            total_passed += p;
            if (rc != 0 && f == 0) {
                total_failed++;
            } else {
                total_failed += f;
            }
            if (rc != 0 && !first_err[0]) {
                snprintf(first_err, sizeof(first_err), "%s", eb[0] ? eb : "validation failed");
            }
        }
        bool ok = (total_failed == 0);
        if (json_out) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_bool(o, "ok", ok);
            csilk_json_add_int(o, "files", (int64_t)file_cnt);
            csilk_json_add_int(o, "rules", (int64_t)total_rules);
            csilk_json_add_int(o, "passed", (int64_t)total_passed);
            csilk_json_add_int(o, "failed", (int64_t)total_failed);
            csilk_json_add_string(o, "error", first_err);
            char* s = csilk_json_serialize_pretty(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
        } else if (ok) {
            printf("OK: validated %zu rule(s), %zu check(s) passed across %zu file(s)\n",
                   total_rules,
                   total_passed,
                   file_cnt);
        } else {
            fprintf(stderr, "FAILED: %zu check(s) failed (%s)\n",
                    total_failed,
                    first_err[0] ? first_err : "rules validation error");
        }
        return ok ? 0 : 1;
    }
    if (strcmp(argv[0], "check") != 0) {
        fprintf(stderr, "Error: unknown execpolicy subcommand '%s' (expected 'check' or 'validate')\n", argv[0]);
        return 1;
    }

    const char*           cwd = ".";
    ai_sandbox_mode_t     sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    bool                  has_sandbox = false;
    ai_approval_policy_t  approval = AI_APPROVAL_ON_REQUEST;
    bool                  has_approval = false;
    bool                  allow_network = false;
    bool                  ignore_rules = false;
    bool                  json_out = false;
    ai_exec_policy_rule_t inline_rules[AI_MAX_EXEC_POLICY_RULES];
    size_t                inline_cnt = 0;
    int                   cmd_idx = -1;

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--") == 0) {
            cmd_idx = i + 1;
            break;
        } else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage: pico-agent execpolicy check [-C <dir>] [-s <sandbox>] [-a <approval>] "
                   "[--allow-network] [--rules <file>]... [--rule <allow|prompt|forbid>:<prefix>]... [--json] -- <command...>\n");
            return 0;
        } else if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0) && i + 1 < argc) {
            cwd = argv[++i];
        } else if ((strcmp(a, "-s") == 0 || strcmp(a, "--sandbox") == 0) && i + 1 < argc) {
            sandbox = ai_sandbox_mode_from_string(argv[++i]);
            has_sandbox = true;
        } else if ((strcmp(a, "-a") == 0 || strcmp(a, "--approval") == 0) && i + 1 < argc) {
            approval = ai_approval_policy_from_string(argv[++i]);
            has_approval = true;
        } else if (strcmp(a, "--allow-network") == 0) {
            allow_network = true;
        } else if (strcmp(a, "--ignore-rules") == 0) {
            ignore_rules = true;
        } else if (strcmp(a, "--json") == 0) {
            json_out = true;
        } else if ((strcmp(a, "--rules") == 0 || strcmp(a, "--rules-file") == 0) && i + 1 < argc) {
            const char* rpath = argv[++i];
            if (inline_cnt < AI_MAX_EXEC_POLICY_RULES) {
                inline_cnt += coding_exec_policy_parse_rules_file(
                    rpath, inline_rules + inline_cnt, AI_MAX_EXEC_POLICY_RULES - inline_cnt);
            }
        } else if (strcmp(a, "--rule") == 0 && i + 1 < argc) {
            const char* spec = argv[++i];
            const char* colon = strchr(spec, ':');
            if (!colon || colon == spec || !colon[1] || inline_cnt >= AI_MAX_EXEC_POLICY_RULES) {
                fprintf(stderr, "Error: invalid --rule '%s' (expected allow|prompt|forbid:<prefix>)\n", spec);
                return 1;
            }
            size_t alen = (size_t)(colon - spec);
            ai_exec_rule_action_t act = AI_EXEC_RULE_NONE;
            if (alen == 5 && strncasecmp(spec, "allow", 5) == 0) {
                act = AI_EXEC_RULE_ALLOW;
            } else if (alen == 6 && strncasecmp(spec, "prompt", 6) == 0) {
                act = AI_EXEC_RULE_PROMPT;
            } else if (alen == 6 && strncasecmp(spec, "forbid", 6) == 0) {
                act = AI_EXEC_RULE_FORBID;
            } else {
                fprintf(stderr, "Error: invalid rule action in '%s'\n", spec);
                return 1;
            }
            inline_rules[inline_cnt].action = act;
            inline_rules[inline_cnt].justification[0] = '\0';
            snprintf(inline_rules[inline_cnt].prefix, sizeof(inline_rules[0].prefix), "%s", colon + 1);
            inline_cnt++;
        } else {
            cmd_idx = i;
            break;
        }
    }

    if (cmd_idx < 0 || cmd_idx >= argc) {
        fprintf(stderr, "Error: command is required after `execpolicy check`\n");
        return 1;
    }

    char   cmd_buf[2048];
    size_t pos = 0;
    cmd_buf[0] = '\0';
    for (int i = cmd_idx; i < argc && pos + 2 < sizeof(cmd_buf); i++) {
        if (i > cmd_idx) {
            cmd_buf[pos++] = ' ';
        }
        const char* tok = argv[i];
        bool needs_quote = (argc - cmd_idx > 1) && (tok[0] == '\0' || strpbrk(tok, " \t\n'\"") != NULL);
        if (needs_quote) {
            if (pos + 2 < sizeof(cmd_buf)) {
                cmd_buf[pos++] = '\'';
            }
            for (const char* q = tok; *q && pos + 2 < sizeof(cmd_buf); q++) {
                if (*q == '\'') {
                    if (pos + 5 < sizeof(cmd_buf)) {
                        memcpy(cmd_buf + pos, "'\\''", 4);
                        pos += 4;
                    } else {
                        break;
                    }
                } else {
                    cmd_buf[pos++] = *q;
                }
            }
            if (pos + 1 < sizeof(cmd_buf)) {
                cmd_buf[pos++] = '\'';
            }
            cmd_buf[pos] = '\0';
        } else {
            size_t alen = strlen(tok);
            size_t take = alen < sizeof(cmd_buf) - pos - 1 ? alen : sizeof(cmd_buf) - pos - 1;
            memcpy(cmd_buf + pos, tok, take);
            pos += take;
            cmd_buf[pos] = '\0';
        }
    }

    pico_coding_config_t cfg;
    pico_coding_config_load_opts_t lopts = {0};
    pico_coding_config_get_default_load_opts(&lopts);
    if (ignore_rules) {
        lopts.ignore_rules = true;
    }
    (void)pico_coding_config_load_ex(cwd, NULL, &lopts, &cfg, NULL, 0);
    if (!has_sandbox && cfg.has_sandbox) {
        sandbox = cfg.sandbox;
    }
    if (!has_approval && cfg.has_approval) {
        approval = cfg.approval;
    }
    ai_exec_policy_rule_t merged[AI_MAX_EXEC_POLICY_RULES];
    size_t                mcnt = 0;
    for (size_t i = 0; i < cfg.exec_rule_count && mcnt < AI_MAX_EXEC_POLICY_RULES; i++) {
        merged[mcnt++] = cfg.exec_rules[i];
    }
    for (size_t i = 0; i < inline_cnt && mcnt < AI_MAX_EXEC_POLICY_RULES; i++) {
        merged[mcnt++] = inline_rules[i];
    }
    coding_exec_policy_set_rules(merged, mcnt);

    csilk_json_t* args = csilk_json_object();
    csilk_json_add_string(args, "command", cmd_buf);
    csilk_json_add_bool(args, "allow_network", allow_network);
    coding_exec_policy_eval_t ev;
    coding_exec_policy_evaluate("shell_exec", args, sandbox, approval, NULL, &ev);
    csilk_json_free(args);
    coding_exec_policy_clear_rules();

    const char* decision = (ev.matched_rule == AI_EXEC_RULE_FORBID)
                               ? "forbid"
                               : (ev.needs_approval ? "prompt" : "allow");
    if (json_out) {
        csilk_json_t* out = csilk_json_object();
        csilk_json_add_string(out, "command", cmd_buf);
        csilk_json_add_string(out, "decision", decision);
        csilk_json_add_bool(out, "needs_approval", ev.needs_approval);
        csilk_json_add_string(out, "matched_rule", exec_rule_action_str_cli(ev.matched_rule));
        csilk_json_add_bool(out, "safe_readonly", ev.is_safe_readonly);
        csilk_json_add_bool(out, "dangerous", ev.is_dangerous);
        csilk_json_add_bool(out, "chained", ev.is_chained);
        csilk_json_add_string(out, "prefix_key", ev.prefix_key);
        csilk_json_add_string(out, "reason", ev.reason);
        csilk_json_add_string(out, "justification", ev.justification);
        char* s = csilk_json_serialize(out, NULL);
        csilk_json_free(out);
        if (s) {
            printf("%s\n", s);
            free(s);
        }
    } else {
        printf("decision:       %s\n", decision);
        printf("needs_approval: %s\n", ev.needs_approval ? "true" : "false");
        printf("matched_rule:   %s\n", exec_rule_action_str_cli(ev.matched_rule));
        printf("safe_readonly:  %s\n", ev.is_safe_readonly ? "true" : "false");
        printf("dangerous:      %s\n", ev.is_dangerous ? "true" : "false");
        printf("chained:        %s\n", ev.is_chained ? "true" : "false");
        if (ev.prefix_key[0]) {
            printf("prefix_key:     %s\n", ev.prefix_key);
        }
        if (ev.reason[0]) {
            printf("reason:         %s\n", ev.reason);
        }
        if (ev.justification[0]) {
            printf("justification:  %s\n", ev.justification);
        }
    }
    return 0;
}

int
pico_cli_run_features(int argc, char** argv)
{
    const char* sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "list";
    int         start = (argc > 0 && argv[0][0] != '-') ? 1 : 0;
    const char* cwd = ".";
    bool        workspace = false;
    bool        json_out = false;
    const char* feat_name = NULL;

    for (int i = start; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage:\n"
                   "  pico-agent features [list] [-C <dir>] [--json]\n"
                   "  pico-agent features enable <name> [--workspace -C <dir>]\n"
                   "  pico-agent features disable <name> [--workspace -C <dir>]\n"
                   "Features: web_search, hooks, mcp_pool, auto_compact, bell, thinking, subagents, memories\n");
            return 0;
        } else if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0) && i + 1 < argc) {
            cwd = argv[++i];
        } else if (strcmp(a, "--workspace") == 0) {
            workspace = true;
        } else if (strcmp(a, "--json") == 0) {
            json_out = true;
        } else if (!feat_name) {
            feat_name = a;
        } else {
            fprintf(stderr, "Error: unknown option '%s'\n", a);
            return 1;
        }
    }

    if (strcmp(sub, "enable") == 0 || strcmp(sub, "disable") == 0) {
        if (!feat_name || !feat_name[0]) {
            fprintf(stderr, "Error: feature name is required\n");
            return 1;
        }
        bool en = (strcmp(sub, "enable") == 0);
        char err_buf[256] = {0};
        if (pico_coding_config_set_feature(feat_name, en, workspace, cwd, err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to update feature");
            return 1;
        }
        printf("Feature '%s' %s (%s)\n", feat_name, en ? "enabled" : "disabled", workspace ? "workspace" : "user");
        return 0;
    }

    if (strcmp(sub, "list") != 0) {
        fprintf(stderr, "Error: unknown features subcommand '%s' (expected list|enable|disable)\n", sub);
        return 1;
    }

    pico_coding_config_t cfg;
    pico_coding_config_load(cwd, NULL, &cfg);
    bool f_ws = cfg.has_web_search ? cfg.web_search : false;
    bool f_hk = cfg.has_hooks_enabled ? cfg.hooks_enabled : true;
    bool f_mp = cfg.has_mcp_pool ? cfg.mcp_pool : true;
    bool f_ac = (cfg.auto_compact_pct >= 0);
    bool f_bl = cfg.has_bell ? cfg.bell : false;
    bool f_th = cfg.has_thinking ? cfg.enable_thinking : false;
    bool f_sa = cfg.has_subagents_enabled ? cfg.subagents_enabled : true;

    if (json_out) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_bool(o, "web_search", f_ws);
        csilk_json_add_bool(o, "hooks", f_hk);
        csilk_json_add_bool(o, "mcp_pool", f_mp);
        csilk_json_add_bool(o, "auto_compact", f_ac);
        csilk_json_add_bool(o, "bell", f_bl);
        csilk_json_add_bool(o, "thinking", f_th);
        csilk_json_add_bool(o, "subagents", f_sa);
        char* s = csilk_json_serialize(o, NULL);
        csilk_json_free(o);
        if (s) {
            printf("%s\n", s);
            free(s);
        }
    } else {
        printf("Features:\n");
        printf("  web_search    %s  (Enable web_search & fetch_webpage tools)\n", f_ws ? "on " : "off");
        printf("  hooks         %s  (Run PreToolUse/PostToolUse/Stop lifecycle hooks)\n", f_hk ? "on " : "off");
        printf("  mcp_pool      %s  (Reuse persistent stdio MCP subprocesses)\n", f_mp ? "on " : "off");
        printf("  auto_compact  %s  (Auto-compact history near context threshold)\n", f_ac ? "on " : "off");
        printf("  bell          %s  (Ring terminal bell on turn completion)\n", f_bl ? "on " : "off");
        printf("  thinking      %s  (Enable reasoning/thinking output by default)\n", f_th ? "on " : "off");
        printf("  subagents     %s  (Enable delegate_task & async subagent tools)\n", f_sa ? "on " : "off");
    }
    return 0;
}
