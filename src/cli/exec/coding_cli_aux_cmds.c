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
