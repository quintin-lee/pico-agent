#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config.h"
#include "cli/config/coding_config_priv.h"
#include "cli/session/coding_session.h"
#include "cli/tui/coding_tui.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/lsp/coding_lsp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/context/coding_skills_priv.h"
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

static bool
binary_on_path(const char* name)
{
    if (!name || !name[0]) {
        return false;
    }
    const char* path_env = getenv("PATH");
    if (!path_env || !path_env[0]) {
        return false;
    }
    const char* p = path_env;
    while (*p) {
        const char* sep = strchr(p, ':');
        size_t      len = sep ? (size_t)(sep - p) : strlen(p);
        if (len > 0 && len < PATH_MAX - 64) {
            char cand[PATH_MAX];
            memcpy(cand, p, len);
            cand[len] = '/';
            snprintf(cand + len + 1, sizeof(cand) - len - 1, "%s", name);
            if (access(cand, X_OK) == 0) {
                return true;
            }
        }
        if (!sep) {
            break;
        }
        p = sep + 1;
    }
    return false;
}

int
pico_cli_run_doctor(int argc, char** argv)
{
    const char* cwd = ".";
    const char* profile = NULL;
    const char* config_path = NULL;
    bool        json_out = false;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage: pico-agent doctor [-C <dir>] [-p <profile>] [--config <path>] [--json]\n");
            return 0;
        } else if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0) && i + 1 < argc) {
            cwd = argv[++i];
        } else if ((strcmp(a, "-p") == 0 || strcmp(a, "--profile") == 0) && i + 1 < argc) {
            profile = argv[++i];
        } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            config_path = argv[++i];
        } else if (strcmp(a, "--json") == 0) {
            json_out = true;
        } else {
            fprintf(stderr, "Error: unknown option '%s'\n", a);
            return 1;
        }
    }

    char ws_real[PATH_MAX];
    if (!realpath(cwd, ws_real)) {
        snprintf(ws_real, sizeof(ws_real), "%s", cwd);
    }

    pico_coding_config_t cfg;
    pico_coding_config_load(ws_real, profile, &cfg);

    char init_err[256] = {0};
    bool runtime_ok = (pico_local_runtime_init(config_path, init_err, sizeof(init_err)) == 0);
    char prov[64] = {0};
    char model[128] = {0};
    char pwarn[256] = {0};
    bool prov_ready = false;
    if (runtime_ok) {
        prov_ready = pico_cli_check_provider_ready(
            cfg.provider[0] ? cfg.provider : NULL, prov, sizeof(prov), model, sizeof(model), pwarn, sizeof(pwarn));
        pico_local_runtime_shutdown();
    } else {
        snprintf(pwarn, sizeof(pwarn), "%s", init_err[0] ? init_err : "runtime init failed");
    }

    char branch[128] = {0};
    int  dirty = 0;
    pico_cli_git_summary(ws_real, branch, sizeof(branch), &dirty);

    bool        bwrap_ok = coding_bwrap_available();
    bool        bwrap_pid = bwrap_ok && coding_bwrap_unshare_pid_available();
    bool        bwrap_ipc = bwrap_ok && coding_bwrap_unshare_ipc_available();
    bool        bwrap_cap = bwrap_ok && coding_bwrap_cap_drop_available();
    bool        landlock_ok = coding_landlock_available();
    int         landlock_abi = coding_landlock_abi_version();
    bool        rg_ok = binary_on_path("rg");
    const char* eff_model = cfg.model[0] ? cfg.model : model;
    int         eff_ctx_win = coding_compact_resolve_context_window_for_model(
        cfg.context_window, eff_model);
    size_t      hooks_count = cfg.hooks.pre_tool_use_count + cfg.hooks.post_tool_use_count +
                              cfg.hooks.stop_count + cfg.hooks.pre_compact_count +
                              cfg.hooks.post_compact_count + cfg.hooks.session_start_count +
                              cfg.hooks.user_prompt_submit_count;

    char   instr_files[16][PATH_MAX];
    size_t instr_cnt = coding_discover_instruction_files(ws_real, instr_files, 16);

    coding_skill_meta_t skills[CODING_SKILL_MAX_DISCOVER];
    size_t              skill_cnt = coding_skills_discover(ws_real, skills, CODING_SKILL_MAX_DISCOVER);

    coding_prompt_meta_t prompts[64];
    size_t               prompt_cnt = coding_prompts_discover(ws_real, prompts, 64);

    coding_local_mcp_server_info_t mcp_srvs[32];
    size_t                         mcp_cnt = coding_local_mcp_list_servers(ws_real, mcp_srvs, 32);
    coding_subagent_def_t          sa_defs[32];
    size_t                         sa_def_cnt = coding_subagent_discover_defs(ws_real, sa_defs, 32);
    int                            sa_mc = 0, sa_md = 0, sa_mt = 0;
    coding_subagent_set_limits(cfg.subagent_max_concurrent,
                               cfg.subagent_max_depth,
                               cfg.subagent_default_max_turns);
    coding_subagent_set_auto_mode(cfg.has_subagent_auto_mode
                                      ? coding_subagent_auto_mode_from_string(cfg.subagent_auto_mode)
                                      : CODING_SUBAGENT_AUTO_BALANCED);
    coding_subagent_get_limits(&sa_mc, &sa_md, &sa_mt);
    const char* sa_auto = coding_subagent_auto_mode_to_string(coding_subagent_get_auto_mode());

    ai_sandbox_mode_t    sb = cfg.has_sandbox ? cfg.sandbox : AI_SANDBOX_WORKSPACE_WRITE;
    ai_approval_policy_t ap = cfg.has_approval ? cfg.approval : AI_APPROVAL_ON_REQUEST;
    const char*          sb_backend = (sb == AI_SANDBOX_DANGER_FULL_ACCESS)
                                          ? "danger-full-access"
                                          : (bwrap_ok ? "bwrap" : (landlock_ok ? "landlock" : "direct"));
    const char*          pers = cfg.personality[0] ? cfg.personality : "pragmatic";
    bool                 f_ws = cfg.has_web_search ? cfg.web_search : false;
    bool                 f_hk = cfg.has_hooks_enabled ? cfg.hooks_enabled : true;
    bool                 f_mp = cfg.has_mcp_pool ? cfg.mcp_pool : true;
    pico_coding_config_apply_lsp_runtime(&cfg);
    csilk_json_t*        lsp_info = coding_lsp_detect_workspace(ws_real);

    if (json_out) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "version", "1.0.0");
        csilk_json_add_string(o, "workspace_root", ws_real);
        csilk_json_add_string(o, "git_branch", branch);
        csilk_json_add_number(o, "git_dirty_count", (double)dirty);
        csilk_json_add_bool(o, "bwrap_available", bwrap_ok);
        csilk_json_add_bool(o, "bwrap_unshare_pid", bwrap_pid);
        csilk_json_add_bool(o, "bwrap_unshare_ipc", bwrap_ipc);
        csilk_json_add_bool(o, "bwrap_cap_drop", bwrap_cap);
        csilk_json_add_bool(o, "landlock_available", landlock_ok);
        csilk_json_add_number(o, "landlock_abi", (double)landlock_abi);
        csilk_json_add_bool(o, "landlock_net_supported", landlock_abi >= 4);
        csilk_json_add_bool(o, "landlock_scope_supported", landlock_abi >= 6);
        csilk_json_add_string(o, "sandbox_backend", sb_backend);
        csilk_json_add_number(o, "context_window", (double)eff_ctx_win);
        csilk_json_add_number(o, "hooks_count", (double)hooks_count);
        csilk_json_add_bool(o, "ripgrep_available", rg_ok);
        csilk_json_add_bool(o, "runtime_ok", runtime_ok);
        csilk_json_add_string(o, "provider", prov[0] ? prov : cfg.provider);
        csilk_json_add_string(o, "model", eff_model);
        csilk_json_add_bool(o, "provider_ready", prov_ready);
        csilk_json_add_string(o, "provider_warning", pwarn);
        csilk_json_add_string(o, "trust_level", cfg.workspace_trust_level);
        csilk_json_add_bool(o, "requirements_loaded", cfg.requirements_enforced);
        csilk_json_add_string(o, "requirements_path", cfg.requirements_path);
        csilk_json_add_string(o, "sandbox_mode", ai_sandbox_mode_to_string(sb));
        csilk_json_add_string(o, "approval_policy", ai_approval_policy_to_string(ap));
        csilk_json_add_string(o, "personality", pers);
        csilk_json_add_bool(o, "web_search", f_ws);
        csilk_json_add_bool(o, "hooks_enabled", f_hk);
        csilk_json_add_bool(o, "mcp_pool", f_mp);
        csilk_json_t* ifarr = csilk_json_array();
        for (size_t i = 0; i < instr_cnt; i++) {
            csilk_json_array_append(ifarr, csilk_json_string_new(instr_files[i]));
        }
        csilk_json_add_array(o, "instruction_files", ifarr);
        csilk_json_add_number(o, "exec_policy_rules_count", (double)cfg.exec_rule_count);
        csilk_json_add_number(o, "skills_count", (double)skill_cnt);
        csilk_json_add_number(o, "prompts_count", (double)prompt_cnt);
        csilk_json_add_number(o, "mcp_servers_count", (double)mcp_cnt);
        csilk_json_add_number(o, "subagent_defs_count", (double)sa_def_cnt);
        csilk_json_add_bool(o, "subagents_enabled", cfg.has_subagents_enabled ? cfg.subagents_enabled : true);
        csilk_json_add_string(o, "subagent_auto_mode", sa_auto);
        csilk_json_t* slim = csilk_json_object();
        csilk_json_add_number(slim, "max_concurrent", (double)sa_mc);
        csilk_json_add_number(slim, "max_depth", (double)sa_md);
        csilk_json_add_number(slim, "default_max_turns", (double)sa_mt);
        csilk_json_add_string(slim, "auto_mode", sa_auto);
        csilk_json_add_object(o, "subagent_limits", slim);
        if (lsp_info) {
            csilk_json_add_object(o, "lsp", lsp_info);
            lsp_info = NULL;
        }
        char* s = csilk_json_serialize(o, NULL);
        csilk_json_free(o);
        if (s) {
            printf("%s\n", s);
            free(s);
        }
    } else {
        printf("pico-agent doctor (v1.0.0)\n");
        if (branch[0]) {
            printf("  workspace:     %s (git:%s, dirty=%d)\n", ws_real, branch, dirty);
        } else {
            printf("  workspace:     %s\n", ws_real);
        }
        printf("  sandbox:       %s (backend=%s, bwrap=%s, unshare_pid=%s, unshare_ipc=%s, cap_drop=%s, landlock=%s/abi=%d)\n",
               ai_sandbox_mode_to_string(sb),
               sb_backend,
               bwrap_ok ? "yes" : "no",
               bwrap_pid ? "yes" : "no",
               bwrap_ipc ? "yes" : "no",
               bwrap_cap ? "yes" : "no",
               landlock_ok ? "yes" : "no",
               landlock_abi);
        printf("  approval:      %s (trust=%s)\n",
               ai_approval_policy_to_string(ap),
               cfg.workspace_trust_level);
        if (cfg.requirements_enforced) {
            printf("  requirements:  %s\n", cfg.requirements_path);
        }
        printf("  ripgrep (rg):  %s\n", rg_ok ? "yes" : "no");
        printf("  provider:      %s / %s (ctx=%d, %s)\n",
               (prov[0] ? prov : (cfg.provider[0] ? cfg.provider : "none")),
               (eff_model[0] ? eff_model : "none"),
               eff_ctx_win,
               prov_ready ? "ready" : (pwarn[0] ? pwarn : "not ready"));
        printf("  personality:   %s (web_search=%s, hooks=%s/%zu, mcp_pool=%s)\n",
               pers,
               f_ws ? "on" : "off",
               f_hk ? "on" : "off",
               hooks_count,
               f_mp ? "on" : "off");
        printf("  discovery:     instructions=%zu rules=%zu skills=%zu prompts=%zu mcp=%zu agents=%zu (auto_mode=%s)\n",
               instr_cnt,
               cfg.exec_rule_count,
               skill_cnt,
               prompt_cnt,
               mcp_cnt,
               sa_def_cnt,
               sa_auto);
        if (lsp_info) {
            bool lsp_en = csilk_json_bool_value(csilk_json_get(lsp_info, "enabled"));
            const csilk_json_t* srvs = csilk_json_get_array(lsp_info, "servers");
            char avail_buf[256] = {0};
            size_t apos = 0;
            if (srvs) {
                size_t sn = csilk_json_array_size(srvs);
                for (size_t i = 0; i < sn; i++) {
                    const csilk_json_t* sv = csilk_json_array_get(srvs, i);
                    if (csilk_json_bool_value(csilk_json_get(sv, "available"))) {
                        const char* ln = csilk_json_get_string(sv, "language");
                        if (ln && apos + strlen(ln) + 2 < sizeof(avail_buf)) {
                            apos += (size_t)snprintf(avail_buf + apos, sizeof(avail_buf) - apos,
                                                     "%s%s", apos ? "," : "", ln);
                        }
                    }
                }
            }
            const char* hint = csilk_json_get_string(lsp_info, "hint");
            printf("  lsp:           %s (servers=%s%s%s)\n",
                   lsp_en ? "on" : "off",
                   avail_buf[0] ? avail_buf : "none",
                   (hint && hint[0]) ? "; " : "",
                   (hint && hint[0]) ? hint : "");
            csilk_json_free(lsp_info);
            lsp_info = NULL;
        }
    }
    if (lsp_info) csilk_json_free(lsp_info);
    return 0;
}
