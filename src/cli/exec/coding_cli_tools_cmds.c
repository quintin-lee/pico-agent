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

int
pico_cli_run_completion(int argc, char** argv)
{
    if (argc < 1 || strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0) {
        fprintf(stderr, "Usage: pico-agent completion <bash|zsh|fish>\n");
        return argc < 1 ? 1 : 0;
    }
    const char* sh = argv[0];
    if (strcmp(sh, "bash") == 0) {
        printf("_pico_agent_completions() {\n"
               "  local cur=\"${COMP_WORDS[COMP_CWORD]}\"\n"
               "  local sub=\"${COMP_WORDS[1]}\"\n"
               "  if [[ ${COMP_CWORD} -eq 1 ]]; then\n"
               "    COMPREPLY=( $(compgen -W \"serve exec cli resume fork sessions review mcp sandbox config completion apply mcp-server execpolicy login logout auth features doctor agents worktree memories app-server runner\" -- \"${cur}\") )\n"
               "  elif [[ ${COMP_CWORD} -eq 2 ]]; then\n"
               "    case \"${sub}\" in\n"
               "      sessions) COMPREPLY=( $(compgen -W \"list search show rename delete export prune\" -- \"${cur}\") ) ;;\n"
               "      mcp) COMPREPLY=( $(compgen -W \"list add get enable disable remove test tools resources read-resource login logout\" -- \"${cur}\") ) ;;\n"
               "      config) COMPREPLY=( $(compgen -W \"show get set unset trust untrust rules profiles\" -- \"${cur}\") ) ;;\n"
               "      execpolicy) COMPREPLY=( $(compgen -W \"check validate test\" -- \"${cur}\") ) ;;\n"
               "      features) COMPREPLY=( $(compgen -W \"list enable disable\" -- \"${cur}\") ) ;;\n"
               "      agents) COMPREPLY=( $(compgen -W \"list show create\" -- \"${cur}\") ) ;;\n"
               "      worktree) COMPREPLY=( $(compgen -W \"list create diff apply merge remove clean\" -- \"${cur}\") ) ;;\n"
               "      memories) COMPREPLY=( $(compgen -W \"list add forget clear\" -- \"${cur}\") ) ;;\n"
               "      auth) COMPREPLY=( $(compgen -W \"status\" -- \"${cur}\") ) ;;\n"
               "      exec) COMPREPLY=( $(compgen -W \"resume --full-auto --auto --search --experimental-json --output-schema -o -C -m\" -- \"${cur}\") ) ;;\n"
               "      completion) COMPREPLY=( $(compgen -W \"bash zsh fish\" -- \"${cur}\") ) ;;\n"
               "      *) COMPREPLY=( $(compgen -W \"-C --cwd --add-dir -s --sandbox -a --approval --full-auto --auto --yolo --approve-for-me --plan --strict-config --ignore-user-config --ignore-rules --no-alt-screen --remote --remote-auth-token-env -m --model --provider --effort -p --profile -c --config --search --no-search --image --output-last-message --output-schema --color --skip-git-repo-check --title --check --dry-run --stat --env --header --bearer-env --with-api-key --base-url --rule --rules --rules-file --allow-network --ephemeral --json --experimental-json --codex-events --thinking --plain --version --help\" -- \"${cur}\") ) ;;\n"
               "    esac\n"
               "  else\n"
               "    COMPREPLY=( $(compgen -W \"-C --cwd --add-dir -s --sandbox -a --approval --full-auto --auto --yolo --approve-for-me --plan --strict-config --ignore-user-config --ignore-rules --no-alt-screen --remote --remote-auth-token-env -m --model --provider --effort -p --profile -c --config --search --no-search --image --output-last-message --output-schema --color --skip-git-repo-check --title --check --dry-run --stat --days --keep --all --env --header --bearer-env --with-api-key --base-url --rule --rules --rules-file --allow-network --ephemeral --json --experimental-json --codex-events --thinking --plain --version --help\" -- \"${cur}\") )\n"
               "  fi\n"
               "}\n"
               "complete -F _pico_agent_completions pico-agent\n");
        return 0;
    }
    if (strcmp(sh, "zsh") == 0) {
        printf("#compdef pico-agent\n"
               "_pico_agent() {\n"
               "  local -a cmds=(serve exec cli resume fork sessions review mcp sandbox config completion apply mcp-server execpolicy login logout auth features doctor agents worktree memories app-server runner)\n"
               "  local -a flags=(-C --cwd --add-dir -s --sandbox -a --approval --full-auto --auto --yolo --approve-for-me --plan --strict-config --ignore-user-config --ignore-rules --no-alt-screen --remote --remote-auth-token-env -m --model --provider --effort -p --profile -c --config --search --no-search --image --output-last-message --output-schema --color --skip-git-repo-check --title --check --dry-run --stat --days --keep --all --env --header --bearer-env --with-api-key --base-url --rule --rules --rules-file --allow-network --ephemeral --json --experimental-json --codex-events --thinking --plain --version --help)\n"
               "  if (( CURRENT == 2 )); then\n"
               "    _describe 'command' cmds\n"
               "  elif (( CURRENT == 3 )); then\n"
               "    case \"${words[2]}\" in\n"
               "      sessions) local -a sub=(list search show rename delete export prune); _describe 'subcommand' sub ;;\n"
               "      mcp) local -a sub=(list add get enable disable remove test tools resources read-resource login logout); _describe 'subcommand' sub ;;\n"
               "      config) local -a sub=(show get set unset trust untrust rules profiles); _describe 'subcommand' sub ;;\n"
               "      execpolicy) local -a sub=(check validate test); _describe 'subcommand' sub ;;\n"
               "      features) local -a sub=(list enable disable); _describe 'subcommand' sub ;;\n"
               "      agents) local -a sub=(list show create); _describe 'subcommand' sub ;;\n"
               "      worktree) local -a sub=(list create diff apply merge remove clean); _describe 'subcommand' sub ;;\n"
               "      memories) local -a sub=(list add forget clear); _describe 'subcommand' sub ;;\n"
               "      auth) local -a sub=(status); _describe 'subcommand' sub ;;\n"
               "      completion) local -a sub=(bash zsh fish); _describe 'shell' sub ;;\n"
               "      exec) local -a sub=(resume); _describe 'subcommand' sub; _describe 'option' flags ;;\n"
               "      *) _describe 'option' flags ;;\n"
               "    esac\n"
               "  else\n"
               "    _describe 'option' flags\n"
               "  fi\n"
               "}\n"
               "compdef _pico_agent pico-agent\n");
        return 0;
    }
    if (strcmp(sh, "fish") == 0) {
        printf("set -l cmds serve exec cli resume fork sessions review mcp sandbox config completion apply mcp-server execpolicy login logout auth features doctor agents worktree memories app-server runner\n"
               "complete -c pico-agent -n \"not __fish_seen_subcommand_from $cmds\" -a \"$cmds\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from sessions\" -a \"list search show rename delete export prune\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from mcp\" -a \"list add get enable disable remove test tools resources read-resource login logout\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from config\" -a \"show get set unset trust untrust rules profiles\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from execpolicy\" -a \"check validate test\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from features\" -a \"list enable disable\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from agents\" -a \"list show create\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from worktree\" -a \"list create diff apply merge remove clean\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from memories\" -a \"list add forget clear\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from auth\" -a \"status\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from exec\" -a \"resume\"\n"
               "complete -c pico-agent -l cwd -s C -d 'Workspace directory'\n"
               "complete -c pico-agent -l sandbox -s s -a 'read-only workspace-write danger-full-access'\n"
               "complete -c pico-agent -l approval -s a -a 'untrusted on-request on-failure never'\n"
               "complete -c pico-agent -l model -s m -d 'Override model'\n"
               "complete -c pico-agent -l search -d 'Enable web_search tools'\n"
               "complete -c pico-agent -l no-search -d 'Disable web_search tools'\n"
               "complete -c pico-agent -l image -s i -d 'Attach image file'\n"
               "complete -c pico-agent -l check -d 'Dry-run validate patch'\n"
               "complete -c pico-agent -l stat -d 'Show patch stats'\n"
               "complete -c pico-agent -l version -s V -d 'Show version'\n"
               "complete -c pico-agent -l help -d 'Show help'\n");
        return 0;
    }
    fprintf(stderr, "Error: unsupported shell '%s' (expected bash, zsh, or fish)\n", sh);
    return 1;
}

int
pico_cli_run_apply(int argc, char** argv)
{
    const char* cwd = ".";
    const char* target_path = NULL;
    const char* patch_file = NULL;
    bool        check_only = false;
    bool        show_stat = false;
    const char* extra_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t      extra_cnt = 0;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage: pico-agent apply [-C <dir>] [--add-dir <dir>] [--path <target-file>] [--check|--dry-run] [--stat] [<patch-file> | -]\n");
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
        } else if (strcmp(a, "--path") == 0 && i + 1 < argc) {
            target_path = argv[++i];
        } else if (strcmp(a, "--check") == 0 || strcmp(a, "--dry-run") == 0) {
            check_only = true;
        } else if (strcmp(a, "--stat") == 0) {
            show_stat = true;
        } else if (!patch_file) {
            patch_file = a;
        } else {
            fprintf(stderr, "Unknown option: %s\n", a);
            return 1;
        }
    }

    char ws_real[PATH_MAX];
    if (!realpath(cwd, ws_real)) {
        fprintf(stderr, "Error: workspace directory does not exist: %s\n", cwd);
        return 1;
    }

    char* patch_text = NULL;
    if (!patch_file || strcmp(patch_file, "-") == 0) {
        patch_text = coding_cli_read_stdin_all();
    } else {
        patch_text = coding_cli_read_file_text_simple(patch_file);
    }
    if (!patch_text || !patch_text[0]) {
        fprintf(stderr, "Error: empty or unreadable patch input\n");
        free(patch_text);
        return 1;
    }

    ai_tool_registry_init();
    ai_permission_set_user_role(1, AI_USER_ROLE_ADMIN);

    csilk_json_t* args = csilk_json_object();
    csilk_json_add_string(args, "patch", patch_text);
    if (target_path && target_path[0]) {
        csilk_json_add_string(args, "path", target_path);
    }
    if (check_only) {
        csilk_json_add_bool(args, "dry_run", true);
    }
    free(patch_text);

    ai_tool_coding_exec_opts_t opts = {
        .workspace_root = ws_real,
        .extra_writable_dirs = extra_cnt > 0 ? extra_dirs : NULL,
        .extra_writable_dir_count = extra_cnt,
        .sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE,
        .approval_policy = AI_APPROVAL_NEVER,
        .tool_call_id = "cli_apply",
    };
    char* res = ai_tools_execute_with_coding(NULL, 1, 0, args, "apply_patch", NULL, NULL, &opts);
    csilk_json_free(args);
    if (!res) {
        fprintf(stderr, "Error: apply_patch failed\n");
        return 1;
    }
    csilk_json_t* parsed = csilk_json_parse(res);
    bool          ok = parsed && csilk_json_as_bool(csilk_json_get(parsed, "ok"), false);
    if (show_stat && ok && parsed) {
        int                 la = (int)csilk_json_as_int64(csilk_json_get(parsed, "lines_added"), 0);
        int                 lr = (int)csilk_json_as_int64(csilk_json_get(parsed, "lines_removed"), 0);
        const csilk_json_t* files = csilk_json_get_array(parsed, "files");
        if (files && csilk_json_is_array(files)) {
            size_t fn = csilk_json_array_size(files);
            for (size_t i = 0; i < fn; i++) {
                const char* fs = csilk_json_string_value(csilk_json_array_get(files, i));
                if (fs) {
                    printf(" %s\n", fs);
                }
            }
            printf("%zu file(s) %s (+%d -%d)\n", fn, check_only ? "checked" : "changed", la, lr);
        } else {
            const char* p = csilk_json_get_string(parsed, "path");
            printf(" %s (+%d -%d)%s\n", p ? p : "file", la, lr, check_only ? " [check]" : "");
        }
    } else {
        printf("%s\n", res);
    }
    csilk_json_free(parsed);
    free(res);
    return ok ? 0 : 1;
}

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

    coding_skill_meta_t skills[64];
    size_t              skill_cnt = coding_skills_discover(ws_real, skills, 64);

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
    }
    return 0;
}

int
pico_cli_run_agents(int argc, char** argv)
{
    const char* sub = "list";
    int         start = 0;
    if (argc > 0 && argv[0][0] != '-') {
        sub = argv[0];
        start = 1;
    }

    const char*       cwd = ".";
    const char*       target = NULL;
    const char*       desc = NULL;
    const char*       when_to_use = NULL;
    const char*       triggers = NULL;
    const char*       auto_mode_arg = NULL;
    ai_sandbox_mode_t mode = AI_SANDBOX_READ_ONLY;
    bool              workspace = false;
    bool              json_out = false;

    for (int i = start; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage:\n"
                   "  pico-agent agents [list] [-C <dir>] [--json]\n"
                   "  pico-agent agents show <name> [-C <dir>] [--json]\n"
                   "  pico-agent agents create <name> [-C <dir>] [--workspace] [--mode read-only|workspace-write] [--description <text>] [--when-to-use <text>] [--triggers <csv>]\n"
                   "  pico-agent agents auto [off|auto|aggressive] [-C <dir>] [--workspace] [--json]\n"
                   "  pico-agent agents route <task> [-C <dir>] [--auto-mode off|auto|aggressive] [--json]\n");
            return 0;
        } else if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0) && i + 1 < argc) {
            cwd = argv[++i];
        } else if (strcmp(a, "--workspace") == 0) {
            workspace = true;
        } else if (strcmp(a, "--mode") == 0 && i + 1 < argc) {
            mode = ai_sandbox_mode_from_string(argv[++i]);
        } else if (strcmp(a, "--description") == 0 && i + 1 < argc) {
            desc = argv[++i];
        } else if (strcmp(a, "--when-to-use") == 0 && i + 1 < argc) {
            when_to_use = argv[++i];
        } else if (strcmp(a, "--triggers") == 0 && i + 1 < argc) {
            triggers = argv[++i];
        } else if (strcmp(a, "--auto-mode") == 0 && i + 1 < argc) {
            auto_mode_arg = argv[++i];
        } else if (strcmp(a, "--json") == 0) {
            json_out = true;
        } else if (!target) {
            target = a;
        } else {
            fprintf(stderr, "Error: unknown option '%s'\n", a);
            return 1;
        }
    }

    char ws_real[PATH_MAX];
    if (!realpath(cwd, ws_real)) {
        snprintf(ws_real, sizeof(ws_real), "%s", cwd);
    }

    if (strcmp(sub, "auto") == 0) {
        if (target && target[0]) {
            if (!coding_subagent_auto_mode_is_valid(target)) {
                fprintf(stderr, "Error: invalid auto mode '%s' (expected off|auto|aggressive)\n", target);
                return 1;
            }
            const char* norm =
                coding_subagent_auto_mode_to_string(coding_subagent_auto_mode_from_string(target));
            char err[256] = {0};
            if (pico_coding_config_set_subagent_auto_mode(
                    norm, workspace, ws_real, err, sizeof(err)) != 0) {
                fprintf(stderr, "Error: %s\n", err[0] ? err : "failed to persist subagents.auto_mode");
                return 1;
            }
            if (json_out) {
                csilk_json_t* o = csilk_json_object();
                csilk_json_add_bool(o, "ok", true);
                csilk_json_add_string(o, "auto_mode", norm);
                csilk_json_add_string(o, "scope", workspace ? "workspace" : "user");
                char* s = csilk_json_serialize(o, NULL);
                csilk_json_free(o);
                if (s) {
                    printf("%s\n", s);
                    free(s);
                }
            } else {
                printf("Set subagents.auto_mode=%s (%s)\n", norm, workspace ? "workspace" : "user");
            }
            return 0;
        }
        pico_coding_config_t cfg;
        pico_coding_config_load(ws_real, NULL, &cfg);
        const char* cur = cfg.has_subagent_auto_mode ? cfg.subagent_auto_mode : "auto";
        if (json_out) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "auto_mode", cur);
            char* s = csilk_json_serialize(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
        } else {
            printf("subagents.auto_mode = %s\n", cur);
        }
        return 0;
    }

    if (strcmp(sub, "route") == 0) {
        if (!target || !target[0]) {
            fprintf(stderr, "Error: task text is required\n");
            return 1;
        }
        pico_coding_config_t cfg;
        pico_coding_config_load(ws_real, NULL, &cfg);
        coding_subagent_auto_mode_t eff_auto =
            (auto_mode_arg && auto_mode_arg[0])
                ? coding_subagent_auto_mode_from_string(auto_mode_arg)
                : (cfg.has_subagent_auto_mode
                       ? coding_subagent_auto_mode_from_string(cfg.subagent_auto_mode)
                       : CODING_SUBAGENT_AUTO_BALANCED);
        if (auto_mode_arg && auto_mode_arg[0] && !coding_subagent_auto_mode_is_valid(auto_mode_arg)) {
            fprintf(stderr, "Error: invalid --auto-mode '%s' (expected off|auto|aggressive)\n", auto_mode_arg);
            return 1;
        }
        coding_subagent_route_input_t rin = {
            .workspace_root = ws_real,
            .user_prompt = target,
            .parent_sandbox = cfg.has_sandbox ? cfg.sandbox : AI_SANDBOX_WORKSPACE_WRITE,
            .parent_approval = cfg.has_approval ? cfg.approval : AI_APPROVAL_ON_REQUEST,
            .auto_mode = eff_auto,
            .subagent_depth = 0,
        };
        coding_subagent_route_t route;
        coding_subagent_route_task(&rin, &route);
        if (json_out) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_bool(o, "should_delegate", route.should_delegate);
            csilk_json_add_string(o, "strategy", coding_subagent_strategy_to_string(route.strategy));
            csilk_json_add_number(o, "confidence", (double)route.confidence);
            csilk_json_add_string(o, "recommended_role", route.recommended_role);
            csilk_json_add_string(o, "secondary_role", route.secondary_role);
            csilk_json_add_string(o, "recommended_mode", ai_sandbox_mode_to_string(route.recommended_mode));
            csilk_json_add_bool(o, "write_capable", route.write_capable);
            csilk_json_add_bool(o, "fork_context", route.fork_context);
            csilk_json_add_string(o, "matched_signals", route.matched_signals);
            csilk_json_add_string(o, "reason", route.reason);
            csilk_json_add_string(o, "auto_mode", coding_subagent_auto_mode_to_string(eff_auto));
            char* s = csilk_json_serialize(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
        } else {
            printf("Auto mode:       %s\n", coding_subagent_auto_mode_to_string(eff_auto));
            printf("Should delegate: %s\n", route.should_delegate ? "yes" : "no");
            printf("Strategy:        %s\n", coding_subagent_strategy_to_string(route.strategy));
            printf("Role:            %s%s%s\n",
                   route.recommended_role,
                   route.secondary_role[0] ? " + " : "",
                   route.secondary_role[0] ? route.secondary_role : "");
            printf("Sandbox mode:    %s (write_capable=%s)\n",
                   ai_sandbox_mode_to_string(route.recommended_mode),
                   route.write_capable ? "yes" : "no");
            printf("Confidence:      %d%%\n", route.confidence);
            if (route.matched_signals[0]) {
                printf("Signals:         %s\n", route.matched_signals);
            }
            printf("Reason:          %s\n", route.reason);
        }
        return 0;
    }

    if (strcmp(sub, "create") == 0) {
        if (!target || !target[0]) {
            fprintf(stderr, "Error: agent name is required\n");
            return 1;
        }
        char out_path[PATH_MAX] = {0};
        char err[256] = {0};
        if (coding_subagent_create_def_file_ex(ws_real,
                                               workspace,
                                               target,
                                               desc,
                                               when_to_use,
                                               triggers,
                                               mode,
                                               out_path,
                                               sizeof(out_path),
                                               err,
                                               sizeof(err)) != 0) {
            fprintf(stderr, "Error: %s\n", err[0] ? err : "failed to create agent definition");
            return 1;
        }
        printf("Created agent definition: %s\n", out_path);
        return 0;
    }

    if (strcmp(sub, "show") == 0) {
        if (!target || !target[0]) {
            fprintf(stderr, "Error: agent name is required\n");
            return 1;
        }
        coding_subagent_def_t def;
        if (!coding_subagent_find_def(ws_real, target, &def)) {
            fprintf(stderr, "Error: agent definition '%s' not found\n", target);
            return 1;
        }
        if (json_out) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "name", def.name);
            csilk_json_add_string(o, "source", def.source);
            csilk_json_add_string(o, "mode", ai_sandbox_mode_to_string(def.mode));
            csilk_json_add_string(o, "description", def.description);
            if (def.when_to_use[0]) {
                csilk_json_add_string(o, "when_to_use", def.when_to_use);
            }
            if (def.triggers[0]) {
                csilk_json_add_string(o, "triggers", def.triggers);
            }
            csilk_json_add_bool(o, "auto_invoke", def.auto_invoke);
            if (def.model[0]) {
                csilk_json_add_string(o, "model", def.model);
            }
            if (def.reasoning_effort[0]) {
                csilk_json_add_string(o, "reasoning_effort", def.reasoning_effort);
            }
            csilk_json_add_number(o, "max_turns", (double)def.max_turns);
            if (def.tools[0]) {
                csilk_json_add_string(o, "tools", def.tools);
            }
            if (def.disallowed_tools[0]) {
                csilk_json_add_string(o, "disallowed_tools", def.disallowed_tools);
            }
            if (def.path[0]) {
                csilk_json_add_string(o, "path", def.path);
            }
            csilk_json_add_string(o, "system_prompt", def.system_prompt);
            char* s = csilk_json_serialize(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
        } else {
            printf("Name:        %s (%s)\n", def.name, def.source);
            printf("Mode:        %s\n", ai_sandbox_mode_to_string(def.mode));
            printf("Auto invoke: %s\n", def.auto_invoke ? "yes" : "no");
            printf("Max turns:   %d\n", def.max_turns);
            if (def.when_to_use[0]) {
                printf("When to use: %s\n", def.when_to_use);
            }
            if (def.triggers[0]) {
                printf("Triggers:    %s\n", def.triggers);
            }
            if (def.model[0]) {
                printf("Model:       %s\n", def.model);
            }
            if (def.reasoning_effort[0]) {
                printf("Effort:      %s\n", def.reasoning_effort);
            }
            if (def.tools[0]) {
                printf("Tools:       %s\n", def.tools);
            }
            if (def.disallowed_tools[0]) {
                printf("Disallowed:  %s\n", def.disallowed_tools);
            }
            if (def.path[0]) {
                printf("Path:        %s\n", def.path);
            }
            printf("Description: %s\n\n%s\n", def.description, def.system_prompt);
        }
        return 0;
    }

    if (strcmp(sub, "list") != 0) {
        fprintf(stderr, "Error: unknown agents subcommand '%s' (expected list|show|create|auto|route)\n", sub);
        return 1;
    }

    pico_coding_config_t lcfg;
    pico_coding_config_load(ws_real, NULL, &lcfg);
    const char* cur_auto = lcfg.has_subagent_auto_mode ? lcfg.subagent_auto_mode : "auto";

    coding_subagent_def_t defs[32];
    size_t                n = coding_subagent_discover_defs(ws_real, defs, 32);
    if (json_out) {
        csilk_json_t* arr = csilk_json_array();
        for (size_t i = 0; i < n; i++) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "name", defs[i].name);
            csilk_json_add_string(o, "source", defs[i].source);
            csilk_json_add_string(o, "mode", ai_sandbox_mode_to_string(defs[i].mode));
            csilk_json_add_string(o, "description", defs[i].description);
            if (defs[i].when_to_use[0]) {
                csilk_json_add_string(o, "when_to_use", defs[i].when_to_use);
            }
            if (defs[i].triggers[0]) {
                csilk_json_add_string(o, "triggers", defs[i].triggers);
            }
            csilk_json_add_bool(o, "auto_invoke", defs[i].auto_invoke);
            csilk_json_add_number(o, "max_turns", (double)defs[i].max_turns);
            if (defs[i].tools[0]) {
                csilk_json_add_string(o, "tools", defs[i].tools);
            }
            if (defs[i].path[0]) {
                csilk_json_add_string(o, "path", defs[i].path);
            }
            csilk_json_array_append(arr, o);
        }
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_string(res, "auto_mode", cur_auto);
        csilk_json_add_array(res, "agents", arr);
        char* s = csilk_json_serialize(res, NULL);
        csilk_json_free(res);
        if (s) {
            printf("%s\n", s);
            free(s);
        }
    } else {
        printf("Available subagent definitions (%zu, auto_mode=%s):\n", n, cur_auto);
        for (size_t i = 0; i < n; i++) {
            printf("  %-14s  [%-9s]  %-15s  %s%s\n",
                   defs[i].name,
                   defs[i].source,
                   ai_sandbox_mode_to_string(defs[i].mode),
                   defs[i].auto_invoke ? "" : "[manual] ",
                   defs[i].description);
        }
    }
    return 0;
}
