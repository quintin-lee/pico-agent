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

int
pico_cli_run_sandbox(int argc, char** argv)
{
    const char*       cwd = ".";
    const char*       extra_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t            extra_cnt = 0;
    ai_sandbox_mode_t sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    bool              has_cli_sandbox = false;
    bool              allow_network = false;
    bool              has_cli_net = false;
    bool              show_status = false;
    bool              json_out = false;
    bool              strict_mode = false;
    const char*       backend_opt = NULL;
    const char*       env_policy_s = NULL;
    int               timeout_ms = 30000;
    bool              verbose = false;
    int               cmd_start = -1;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--") == 0) {
            cmd_start = i + 1;
            break;
        } else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage: pico-agent sandbox [-C <dir>] [--add-dir <dir>] [-s <mode>] [--allow-network] [--env-policy <core|all|none>] [--backend <auto|bwrap|landlock|direct>] [--strict] [--timeout-ms <ms>] [--status] [--json] [-v] [--] <command...>\n");
            return 0;
        } else if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0 || strcmp(a, "--cd") == 0) &&
                   i + 1 < argc) {
            cwd = argv[++i];
        } else if (strcmp(a, "--add-dir") == 0 && i + 1 < argc) {
            if (extra_cnt < AI_MAX_EXTRA_WRITABLE_DIRS) {
                extra_dirs[extra_cnt++] = argv[++i];
            } else {
                i++;
            }
        } else if ((strcmp(a, "-s") == 0 || strcmp(a, "--sandbox") == 0) && i + 1 < argc) {
            sandbox = ai_sandbox_mode_from_string(argv[++i]);
            has_cli_sandbox = true;
        } else if (strcmp(a, "--allow-network") == 0) {
            allow_network = true;
            has_cli_net = true;
        } else if (strcmp(a, "--status") == 0) {
            show_status = true;
        } else if (strcmp(a, "--json") == 0) {
            json_out = true;
        } else if (strcmp(a, "--strict") == 0) {
            strict_mode = true;
        } else if (strcmp(a, "--backend") == 0 && i + 1 < argc) {
            backend_opt = argv[++i];
            if (strcmp(backend_opt, "auto") != 0 && strcmp(backend_opt, "bwrap") != 0 &&
                strcmp(backend_opt, "landlock") != 0 && strcmp(backend_opt, "direct") != 0) {
                fprintf(stderr, "Error: invalid --backend '%s' (expected auto|bwrap|landlock|direct)\n", backend_opt);
                return 1;
            }
        } else if (strcmp(a, "--env-policy") == 0 && i + 1 < argc) {
            env_policy_s = argv[++i];
        } else if (strcmp(a, "--timeout-ms") == 0 && i + 1 < argc) {
            int t = atoi(argv[++i]);
            if (t > 0 && t <= 300000) {
                timeout_ms = t;
            }
        } else if (strcmp(a, "-v") == 0 || strcmp(a, "--verbose") == 0) {
            verbose = true;
        } else {
            cmd_start = i;
            break;
        }
    }

    char ws_real[PATH_MAX];
    if (!realpath(cwd, ws_real)) {
        fprintf(stderr, "Error: workspace directory does not exist: %s\n", cwd);
        return 1;
    }

    pico_coding_config_t cfg;
    pico_coding_config_load(ws_real, NULL, &cfg);
    pico_config_requirements_t req;
    pico_coding_requirements_load(&req, false, NULL, 0);

    if (!has_cli_sandbox && cfg.has_sandbox) {
        sandbox = cfg.sandbox;
    }
    if (!has_cli_net && !allow_network && cfg.has_sandbox_network && cfg.sandbox_network_access) {
        allow_network = true;
    }

    if (show_status) {
        bool        bwrap_ok = coding_bwrap_available();
        bool        bwrap_pid = bwrap_ok && coding_bwrap_unshare_pid_available();
        bool        bwrap_ipc = bwrap_ok && coding_bwrap_unshare_ipc_available();
        bool        bwrap_cap = bwrap_ok && coding_bwrap_cap_drop_available();
        bool        ll_ok = coding_landlock_available();
        int         ll_abi = coding_landlock_abi_version();
        const char* eff_backend = (sandbox == AI_SANDBOX_DANGER_FULL_ACCESS)
                                      ? "danger-full-access"
                                      : (bwrap_ok ? "bwrap" : (ll_ok ? "landlock" : "direct"));
        if (json_out) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "sandbox_mode", ai_sandbox_mode_to_string(sandbox));
            csilk_json_add_string(o, "sandbox_backend", eff_backend);
            csilk_json_add_bool(o, "bwrap_available", bwrap_ok);
            csilk_json_add_bool(o, "bwrap_unshare_pid", bwrap_pid);
            csilk_json_add_bool(o, "bwrap_unshare_ipc", bwrap_ipc);
            csilk_json_add_bool(o, "bwrap_cap_drop", bwrap_cap);
            csilk_json_add_bool(o, "landlock_available", ll_ok);
            csilk_json_add_number(o, "landlock_abi", (double)ll_abi);
            csilk_json_add_bool(o, "landlock_net_supported", ll_abi >= 4);
            csilk_json_add_bool(o, "landlock_scope_supported", ll_abi >= 6);
            csilk_json_add_bool(o, "sandbox_network_access", allow_network);
            csilk_json_add_bool(o, "requirements_loaded", req.loaded);
            if (req.loaded) {
                csilk_json_add_string(o, "requirements_path", req.source_path);
            }
            char* s = csilk_json_serialize(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
        } else {
            printf("sandbox_mode: %s\n"
                   "sandbox_backend: %s\n"
                   "bwrap: %s (pid=%s ipc=%s cap_drop=%s)\n"
                   "landlock: %s (abi=%d net=%s scope=%s)\n"
                   "network_access: %s\n",
                   ai_sandbox_mode_to_string(sandbox),
                   eff_backend,
                   bwrap_ok ? "yes" : "no",
                   bwrap_pid ? "yes" : "no",
                   bwrap_ipc ? "yes" : "no",
                   bwrap_cap ? "yes" : "no",
                   ll_ok ? "yes" : "no",
                   ll_abi,
                   ll_abi >= 4 ? "yes" : "no",
                   ll_abi >= 6 ? "yes" : "no",
                   allow_network ? "allow" : "blocked");
            if (req.loaded) {
                printf("requirements: %s\n", req.source_path);
            }
        }
        return 0;
    }

    if (cmd_start < 0 || cmd_start >= argc) {
        fprintf(stderr, "Usage: pico-agent sandbox [options] -- <command...>\n");
        return 1;
    }

    if (has_cli_sandbox && !pico_coding_requirements_allows_sandbox(&req, sandbox)) {
        fprintf(stderr,
                "Error: sandbox mode '%s' is disallowed by requirements (%s)\n",
                ai_sandbox_mode_to_string(sandbox),
                req.source_path);
        return 1;
    }
    if (has_cli_net && allow_network && !pico_coding_requirements_allows_sandbox_network(&req, true)) {
        fprintf(stderr,
                "Error: --allow-network is disallowed by requirements (%s)\n",
                req.source_path);
        return 1;
    }
    if (!pico_coding_requirements_allows_sandbox_network(&req, allow_network)) {
        allow_network = false;
    }

    char   cmd_buf[8192];
    size_t pos = 0;
    cmd_buf[0] = '\0';
    if (argc - cmd_start == 1) {
        snprintf(cmd_buf, sizeof(cmd_buf), "%s", argv[cmd_start]);
    } else {
        for (int i = cmd_start; i < argc; i++) {
            if (i > cmd_start && pos + 2 < sizeof(cmd_buf)) {
                cmd_buf[pos++] = ' ';
            }
            char esc[4096];
            if (!coding_cli_shell_escape_single_quoted(argv[i], esc, sizeof(esc))) {
                fprintf(stderr, "Error: command argument too long\n");
                return 1;
            }
            size_t alen = strlen(esc);
            if (pos + alen + 1 >= sizeof(cmd_buf)) {
                fprintf(stderr, "Error: command too long\n");
                return 1;
            }
            memcpy(cmd_buf + pos, esc, alen);
            pos += alen;
            cmd_buf[pos] = '\0';
        }
    }

    if (env_policy_s && env_policy_s[0]) {
        cfg.env_policy.mode = ai_env_policy_mode_from_string(env_policy_s);
    }
    coding_shell_env_policy_set(&cfg.env_policy);

    const char* old_backend_env = getenv("PICO_AGENT_SANDBOX_BACKEND");
    char*       old_backend = old_backend_env ? strdup(old_backend_env) : NULL;
    const char* old_strict_env = getenv("PICO_AGENT_SANDBOX_STRICT");
    char*       old_strict = old_strict_env ? strdup(old_strict_env) : NULL;
    if (backend_opt) {
        if (strcmp(backend_opt, "auto") == 0) {
            unsetenv("PICO_AGENT_SANDBOX_BACKEND");
        } else {
            setenv("PICO_AGENT_SANDBOX_BACKEND", backend_opt, 1);
        }
    }
    if (strict_mode) {
        setenv("PICO_AGENT_SANDBOX_STRICT", "1", 1);
    }

    coding_shell_result_t sres;
    coding_shell_run_ex(ws_real,
                        extra_cnt > 0 ? extra_dirs : NULL,
                        extra_cnt,
                        NULL,
                        cmd_buf,
                        sandbox,
                        allow_network,
                        timeout_ms,
                        NULL,
                        coding_cli_shell_print_chunk,
                        NULL,
                        &sres);

    if (backend_opt) {
        if (old_backend) {
            setenv("PICO_AGENT_SANDBOX_BACKEND", old_backend, 1);
        } else {
            unsetenv("PICO_AGENT_SANDBOX_BACKEND");
        }
    }
    if (strict_mode) {
        if (old_strict) {
            setenv("PICO_AGENT_SANDBOX_STRICT", old_strict, 1);
        } else {
            unsetenv("PICO_AGENT_SANDBOX_STRICT");
        }
    }
    free(old_backend);
    free(old_strict);

    if (verbose) {
        fprintf(stderr,
                "[sandbox] backend=%s mode=%s net=%s env=%s exit=%d\n",
                sres.sandbox_backend,
                ai_sandbox_mode_to_string(sandbox),
                allow_network ? "allow" : "blocked",
                ai_env_policy_mode_to_string(cfg.env_policy.mode),
                sres.exit_code);
    }
    if (strcmp(sres.sandbox_backend, "unavailable") == 0 && sres.stderr_buf && sres.stderr_buf[0]) {
        fprintf(stderr, "Error: %s\n", sres.stderr_buf);
    }
    int rc = sres.timed_out ? 124 : sres.exit_code;
    coding_shell_result_free(&sres);
    coding_shell_env_policy_reset();
    return rc;
}
