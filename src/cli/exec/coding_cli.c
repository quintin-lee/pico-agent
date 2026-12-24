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
#include "services/ai/trace/otel.h"
#include "cli/config/coding_config_priv.h"
#include "services/ai/model/provider.h"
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
#include <curl/curl.h>

volatile bool g_cli_cancel = false;
bool          g_cli_codex_events = false;
bool          g_cli_verbose = false;
char          g_cli_thread_id[64] = {0};

void
coding_cli_sigint_handler(int sig)
{
    (void)sig;
    g_cli_cancel = true;
}

static bool
file_readable(const char* path)
{
    return path && path[0] && access(path, R_OK) == 0;
}

bool
coding_cli_shell_escape_single_quoted(const char* src, char* out, size_t cap)
{
    if (!src || !out || cap < 3) {
        return false;
    }
    size_t pos = 0;
    out[pos++] = '\'';
    for (const char* p = src; *p; p++) {
        if (*p == '\'') {
            if (pos + 4 >= cap) {
                return false;
            }
            memcpy(out + pos, "'\\''", 4);
            pos += 4;
        } else {
            if (pos + 1 >= cap) {
                return false;
            }
            out[pos++] = *p;
        }
    }
    if (pos + 2 > cap) {
        return false;
    }
    out[pos++] = '\'';
    out[pos] = '\0';
    return true;
}

int
pico_local_runtime_init(const char* explicit_config_path, char* err_buf, size_t err_cap)
{
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "curl_global_init failed");
        }
        return -1;
    }

    char resolved_cfg[PATH_MAX] = {0};
    bool explicit_cfg = false;
    if (explicit_config_path && explicit_config_path[0]) {
        if (!file_readable(explicit_config_path)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "config file not readable: %s", explicit_config_path);
            }
            curl_global_cleanup();
            return -1;
        }
        snprintf(resolved_cfg, sizeof(resolved_cfg), "%s", explicit_config_path);
        explicit_cfg = true;
    } else {
        const char* env_cfg = getenv("AI_CONFIG");
        if (env_cfg && file_readable(env_cfg)) {
            snprintf(resolved_cfg, sizeof(resolved_cfg), "%s", env_cfg);
            explicit_cfg = true;
        } else {
            const char* home = getenv("HOME");
            if (home && home[0]) {
                char candidate[PATH_MAX];
                if (snprintf(candidate, sizeof(candidate), "%s/.pico-agent/ai.json", home) <
                        (int)sizeof(candidate) &&
                    file_readable(candidate)) {
                    snprintf(resolved_cfg, sizeof(resolved_cfg), "%s", candidate);
                }
            }
            if (!resolved_cfg[0] && file_readable("config/ai.json")) {
                snprintf(resolved_cfg, sizeof(resolved_cfg), "config/ai.json");
            }
            if (!resolved_cfg[0]) {
                char exe_path[PATH_MAX];
                ssize_t elen = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
                if (elen > 0) {
                    exe_path[elen] = '\0';
                    char* slash = strrchr(exe_path, '/');
                    if (slash && slash != exe_path) {
                        *slash = '\0';
                        char exe_cfg[PATH_MAX];
                        if (snprintf(exe_cfg, sizeof(exe_cfg), "%s/config/ai.json", exe_path) <
                                (int)sizeof(exe_cfg) &&
                            file_readable(exe_cfg)) {
                            snprintf(resolved_cfg, sizeof(resolved_cfg), "%s", exe_cfg);
                        }
                    }
                }
            }
        }
    }

    if (resolved_cfg[0]) {
        setenv("AI_CONFIG", resolved_cfg, 1);
    }

    ai_config_provider_init(NULL);
    if (!explicit_cfg) {
        const char* env_key = getenv("AI_API_KEY");
        if (!env_key || !env_key[0]) {
            env_key = getenv("OPENAI_API_KEY");
        }
        char auth_prov[64] = {0};
        char auth_key[512] = {0};
        char auth_url[512] = {0};
        char auth_model[128] = {0};
        bool loaded_auth = false;
        if (!env_key || !env_key[0]) {
            const char* pref_prov = getenv("AI_PROVIDER");
            if (pico_coding_auth_load((pref_prov && pref_prov[0]) ? pref_prov : NULL,
                                      auth_prov,
                                      sizeof(auth_prov),
                                      auth_key,
                                      sizeof(auth_key),
                                      auth_url,
                                      sizeof(auth_url),
                                      auth_model,
                                      sizeof(auth_model)) == 0) {
                setenv("AI_API_KEY", auth_key, 0);
                loaded_auth = true;
            }
        }
        const char* env_endpoint = getenv("AI_API_ENDPOINT");
        if (!env_endpoint || !env_endpoint[0]) {
            env_endpoint = getenv("OPENAI_BASE_URL");
        }
        if ((!env_endpoint || !env_endpoint[0]) && loaded_auth && auth_url[0]) {
            env_endpoint = auth_url;
        }
        const char* env_model = getenv("AI_MODEL");
        if ((!env_model || !env_model[0]) && loaded_auth && auth_model[0]) {
            env_model = auth_model;
        }
        if ((env_endpoint && env_endpoint[0]) || (env_model && env_model[0])) {
            ai_config_provider_apply_env_overrides(env_endpoint, env_model);
        }
    }
    ai_tool_registry_init();
    ai_permission_set_user_role(1, AI_USER_ROLE_ADMIN);
    ai_provider_set_local_runtime_default(true);
    return 0;
}

void
pico_local_runtime_shutdown(void)
{
    ai_provider_set_local_runtime_default(false);
    ai_otel_flush_and_shutdown(2000);
    coding_subagent_shutdown_all();
    coding_bg_proc_stop_all();
    coding_local_mcp_invalidate_cache();
    coding_hooks_clear();
    coding_exec_policy_clear_rules();
    coding_shell_env_policy_reset();
    ai_config_provider_shutdown();
    curl_global_cleanup();
}

void
coding_cli_print_exec_usage(void)
{
    printf("Usage: pico-agent exec [resume --last|<id> | review ...] [options] <prompt>\n"
           "Options:\n"
           "  -C, --cd, --cwd <dir>  Workspace directory (default: .)\n"
           "  --add-dir <dir>        Add extra writable directory (repeatable)\n"
           "  -s, --sandbox <mode>   read-only | workspace-write | danger-full-access\n"
           "  -a, --approval <pol>   untrusted | on-request | on-failure | never\n"
           "  --full-auto            Shortcut: --sandbox workspace-write --approval on-request\n"
           "  --auto, --yolo         Shortcut: --sandbox workspace-write --approval never\n"
           "  --approve-for-me       Auto-approve inside workspace-write sandbox (preserves -s)\n"
           "  --dangerously-bypass-approvals-and-sandbox\n"
           "                         Shortcut: --sandbox danger-full-access --approval never\n"
           "  --plan                 Shortcut: --sandbox read-only --approval on-request\n"
           "  --strict-config        Error out on invalid or unrecognized config fields\n"
           "  --ignore-user-config   Do not load user config files (auth.json still used)\n"
           "  --ignore-rules         Do not load execpolicy .rules files or inline rules\n"
           "  --remote <ADDR>        Connect to remote app-server (unix://PATH) or HTTP serve\n"
           "  --remote-auth-token-env <ENV>\n"
           "                         Env var containing Bearer token for remote HTTP mode\n"
           "  -m, --model <name>     Override model name\n"
           "  --provider <id>        Override provider id\n"
           "  --effort <level>       Reasoning effort: auto | minimal | low | medium | high | xhigh\n"
           "  --fast                 Shortcut: enable fast service_tier (priority)\n"
           "  -p, --profile <name>   Load named profile from config.json\n"
           "  -c <key=value>         Override config setting (repeatable)\n"
           "  --max-turns <n>        Max tool-use iterations per segment (default: %d; use -c auto_continue=true to continue across segments)\n"
           "  --config <path>        Path to ai.json config file\n"
           "  --ephemeral            Do not persist session to disk\n"
           "  -o, --output-last-message <file>\n"
           "                         Write final assistant message to file\n"
           "  --output-schema <file> Validate final response against JSON output requirement\n"
           "  --thinking             Enable reasoning/thinking output\n"
           "  --search               Enable web_search / fetch_webpage tools\n"
           "  --no-search            Disable web_search / fetch_webpage tools\n"
           "  -i, --image <path>     Attach image file for Vision analysis (repeatable, max 3)\n"
           "  --color <mode>         auto | always | never\n"
           "  --skip-git-repo-check  Allow running outside a git repository\n"
           "  --json                 Emit NDJSON events on stdout\n"
           "  --experimental-json    Emit Codex-canonical JSONL events (thread/turn/item)\n"
           "  -v, --verbose          Show thinking, tool calls, diffs, and progress on stderr\n"
           "  --help                 Show this help message\n"
           "Tips: Use @path to attach files and $skill-name to invoke local SKILL.md.\n",
           AI_CODING_DEFAULT_MAX_TURNS);
}

void
coding_cli_print_cli_usage(void)
{
    printf("Usage: pico-agent cli [options] [initial prompt]\n"
           "Options:\n"
           "  -C, --cd, --cwd <dir>  Workspace directory (default: .)\n"
           "  --add-dir <dir>        Add extra writable directory (repeatable)\n"
           "  -s, --sandbox <mode>   read-only | workspace-write | danger-full-access\n"
           "  -a, --approval <pol>   untrusted | on-request | on-failure | never\n"
           "  --full-auto            Shortcut: --sandbox workspace-write --approval on-request\n"
           "  --auto, --yolo         Shortcut: --sandbox workspace-write --approval never\n"
           "  --approve-for-me       Auto-approve inside workspace-write sandbox (preserves -s)\n"
           "  --dangerously-bypass-approvals-and-sandbox\n"
           "                         Shortcut: --sandbox danger-full-access --approval never\n"
           "  --plan                 Shortcut: --sandbox read-only --approval on-request\n"
           "  --strict-config        Error out on invalid or unrecognized config fields\n"
           "  --ignore-user-config   Do not load user config files (auth.json still used)\n"
           "  --ignore-rules         Do not load execpolicy .rules files or inline rules\n"
           "  --remote <ADDR>        Connect to remote app-server (unix://PATH) or HTTP serve\n"
           "  --remote-auth-token-env <ENV>\n"
           "                         Env var containing Bearer token for remote HTTP mode\n"
           "  -m, --model <name>     Override model name\n"
           "  --provider <id>        Override provider id\n"
           "  --effort <level>       Reasoning effort: auto | minimal | low | medium | high | xhigh\n"
           "  --fast                 Shortcut: enable fast service_tier (priority)\n"
           "  -p, --profile <name>   Load named profile from config.json\n"
           "  -c <key=value>         Override config setting (repeatable)\n"
           "  --max-turns <n>        Max tool-use iterations per segment (default: %d; use -c auto_continue=true to continue across segments)\n"
           "  --config <path>        Path to ai.json config file\n"
           "  --thinking             Enable reasoning/thinking output\n"
           "  --search               Enable web_search / fetch_webpage tools\n"
           "  --no-search            Disable web_search / fetch_webpage tools\n"
           "  -i, --image <path>     Attach image file for Vision analysis (repeatable, max 3)\n"
           "  --color <mode>         auto | always | never\n"
           "  --skip-git-repo-check  Allow running outside a git repository\n"
           "  --continue, -c         Resume latest session for this workspace\n"
           "  --resume <id>          Resume a specific session by ID or prefix\n"
           "  --ephemeral            Do not persist session to disk\n"
           "  --no-alt-screen        Disable alternate screen mode in TUI (inline scrollback)\n"
           "  --plain                Use line-oriented REPL instead of full-screen TUI\n"
           "  -v, --verbose          Show thinking, tool calls, diffs, and progress on stderr\n"
           "  --help                 Show this help message\n"
           "Commands:\n"
           "  /help /mode /cwd /sandbox /approval /model /provider /effort /thinking\n"
           "  /diff /undo /compact /status /sessions /resume /fork /skills /mcp /retry\n"
           "  /search /fetch /tools /export /copy /init /clear /exit\n"
           "  !<cmd>                 Run shell command directly in workspace\n"
           "  @path / $skill         Attach file or local skill into prompt context\n",
           AI_CODING_DEFAULT_MAX_TURNS);
}

int
coding_cli_parse_opts(int argc, char** argv, cli_opts_t* opts, bool allow_positional)
{
    memset(opts, 0, sizeof(*opts));
    opts->cwd = ".";
    opts->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    opts->approval = AI_APPROVAL_ON_REQUEST;
    opts->max_turns = AI_CODING_DEFAULT_MAX_TURNS;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            opts->help = true;
            return 0;
        } else if ((strcmp(a, "--cwd") == 0 || strcmp(a, "--cd") == 0 || strcmp(a, "-C") == 0) &&
                   i + 1 < argc) {
            opts->cwd = argv[++i];
        } else if (strcmp(a, "--add-dir") == 0 && i + 1 < argc) {
            if (opts->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS) {
                opts->extra_writable_dirs[opts->extra_writable_dir_count++] = argv[++i];
            } else {
                i++;
            }
        } else if ((strcmp(a, "--sandbox") == 0 || strcmp(a, "-s") == 0) && i + 1 < argc) {
            opts->sandbox = ai_sandbox_mode_from_string(argv[++i]);
            opts->has_sandbox = true;
        } else if ((strcmp(a, "--approval") == 0 || strcmp(a, "--ask-for-approval") == 0 ||
                    strcmp(a, "-a") == 0) &&
                   i + 1 < argc) {
            opts->approval = ai_approval_policy_from_string(argv[++i]);
            opts->has_approval = true;
        } else if (strcmp(a, "--full-auto") == 0) {
            opts->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            opts->approval = AI_APPROVAL_ON_REQUEST;
            opts->has_sandbox = true;
            opts->has_approval = true;
        } else if (strcmp(a, "--auto") == 0 || strcmp(a, "--yolo") == 0) {
            opts->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            opts->approval = AI_APPROVAL_NEVER;
            opts->has_sandbox = true;
            opts->has_approval = true;
        } else if (strcmp(a, "--approve-for-me") == 0) {
            opts->approve_for_me = true;
            opts->approval = AI_APPROVAL_NEVER;
            opts->has_approval = true;
            if (!opts->has_sandbox) {
                opts->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
                opts->has_sandbox = true;
            }
        } else if (strcmp(a, "--strict-config") == 0) {
            opts->strict_config = true;
        } else if (strcmp(a, "--ignore-user-config") == 0) {
            opts->ignore_user_config = true;
        } else if (strcmp(a, "--ignore-rules") == 0) {
            opts->ignore_rules = true;
        } else if (strcmp(a, "--no-alt-screen") == 0) {
            opts->no_alt_screen = true;
        } else if (strcmp(a, "--remote") == 0 && i + 1 < argc) {
            opts->remote_url = argv[++i];
        } else if (strcmp(a, "--remote-auth-token-env") == 0 && i + 1 < argc) {
            opts->remote_auth_token_env = argv[++i];
        } else if (strcmp(a, "--dangerously-bypass-approvals-and-sandbox") == 0) {
            opts->sandbox = AI_SANDBOX_DANGER_FULL_ACCESS;
            opts->approval = AI_APPROVAL_NEVER;
            opts->has_sandbox = true;
            opts->has_approval = true;
        } else if (strcmp(a, "--plan") == 0) {
            opts->sandbox = AI_SANDBOX_READ_ONLY;
            opts->approval = AI_APPROVAL_ON_REQUEST;
            opts->has_sandbox = true;
            opts->has_approval = true;
        } else if ((strcmp(a, "--model") == 0 || strcmp(a, "-m") == 0) && i + 1 < argc) {
            opts->model = argv[++i];
        } else if (strcmp(a, "--provider") == 0 && i + 1 < argc) {
            opts->provider = argv[++i];
        } else if (strcmp(a, "--effort") == 0 && i + 1 < argc) {
            opts->reasoning_effort = argv[++i];
        } else if (strcmp(a, "--fast") == 0) {
            opts->fast_mode = true;
        } else if ((strcmp(a, "--profile") == 0 || strcmp(a, "-p") == 0) && i + 1 < argc) {
            opts->profile = argv[++i];
        } else if (strcmp(a, "-c") == 0 && i + 1 < argc && strchr(argv[i + 1], '=') != NULL) {
            if (opts->config_override_count < 32) {
                opts->config_overrides[opts->config_override_count++] = argv[++i];
            } else {
                i++;
            }
        } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            opts->config_path = argv[++i];
        } else if (strcmp(a, "--continue") == 0 || strcmp(a, "-c") == 0) {
            opts->continue_latest = true;
        } else if (strcmp(a, "--resume") == 0 && i + 1 < argc) {
            opts->resume_id = argv[++i];
        } else if (strcmp(a, "--worktree") == 0 || strcmp(a, "-w") == 0) {
            opts->use_worktree = true;
            if (i + 1 < argc && argv[i + 1][0] != '-' &&
                strcmp(a, "--worktree") == 0 && opts->prompt == NULL && i + 2 < argc) {
                opts->worktree_name = argv[++i];
            }
        } else if (strncmp(a, "--worktree=", 11) == 0) {
            opts->use_worktree = true;
            if (a[11]) {
                opts->worktree_name = a + 11;
            }
        } else if (strcmp(a, "--worktree-base") == 0 && i + 1 < argc) {
            opts->use_worktree = true;
            opts->worktree_base = argv[++i];
        } else if (strcmp(a, "--ephemeral") == 0) {
            opts->ephemeral = true;
        } else if ((strcmp(a, "--output-last-message") == 0 || strcmp(a, "-o") == 0) &&
                   i + 1 < argc) {
            opts->output_last_message = argv[++i];
        } else if (strcmp(a, "--output-schema") == 0 && i + 1 < argc) {
            opts->output_schema_path = argv[++i];
        } else if (strcmp(a, "--max-turns") == 0 && i + 1 < argc) {
            int mt = atoi(argv[++i]);
            if (mt > 0 && mt <= AI_CODING_MAX_TURNS_LIMIT) {
                opts->max_turns = mt;
                opts->has_max_turns = true;
            }
        } else if (strcmp(a, "--json") == 0) {
            opts->json_output = true;
        } else if (strcmp(a, "--experimental-json") == 0 || strcmp(a, "--codex-events") == 0) {
            opts->json_output = true;
            opts->codex_events = true;
        } else if (strcmp(a, "--thinking") == 0) {
            opts->enable_thinking = true;
            opts->has_thinking = true;
        } else if (strcmp(a, "--search") == 0 || strcmp(a, "--web-search") == 0) {
            opts->enable_web_search = true;
            opts->has_web_search = true;
        } else if (strcmp(a, "--no-search") == 0 || strcmp(a, "--no-web-search") == 0) {
            opts->enable_web_search = false;
            opts->has_web_search = true;
        } else if ((strcmp(a, "-i") == 0 || strcmp(a, "--image") == 0) && i + 1 < argc) {
            if (opts->image_count < AI_VISION_MAX_IMAGES) {
                opts->image_paths[opts->image_count++] = argv[++i];
            } else {
                i++;
            }
        } else if (strcmp(a, "--color") == 0 && i + 1 < argc) {
            opts->color_mode = argv[++i];
        } else if (strcmp(a, "--skip-git-repo-check") == 0) {
            opts->skip_git_repo_check = true;
        } else if (strcmp(a, "--plain") == 0) {
            opts->plain = true;
        } else if (strcmp(a, "-v") == 0 || strcmp(a, "--verbose") == 0) {
            opts->verbose = true;
        } else if (allow_positional && !opts->prompt) {
            opts->prompt = a;
        } else {
            fprintf(stderr, "Unknown option: %s\n", a);
            return -1;
        }
    }
    return 0;
}

int
coding_cli_apply_layered_config(const char* ws_real, cli_opts_t* opts, pico_coding_config_t* out_cfg)
{
    pico_coding_config_load_opts_t load_opts = {
        .strict = opts->strict_config,
        .ignore_user_config = opts->ignore_user_config,
        .ignore_rules = opts->ignore_rules,
    };
    pico_coding_config_set_default_load_opts(&load_opts);
    char cfg_err[256] = {0};
    if (pico_coding_config_load_ex(ws_real, opts->profile, &load_opts, out_cfg, cfg_err, sizeof(cfg_err)) != 0) {
        fprintf(stderr, "Config error: %s\n", cfg_err[0] ? cfg_err : "invalid configuration");
        return -1;
    }
    for (size_t i = 0; i < opts->config_override_count; i++) {
        if (pico_coding_config_apply_override(out_cfg, opts->config_overrides[i]) != 0) {
            if (opts->strict_config) {
                fprintf(stderr, "Config error: invalid -c override: %s\n", opts->config_overrides[i]);
                return -1;
            }
            fprintf(stderr, "WARN: ignored invalid -c override: %s\n", opts->config_overrides[i]);
        }
    }
    coding_exec_policy_set_rules(out_cfg->exec_rules, out_cfg->exec_rule_count);
    coding_shell_env_policy_set(&out_cfg->env_policy);
    coding_hooks_set(&out_cfg->hooks);
    if (out_cfg->has_hooks_enabled) {
        coding_hooks_set_enabled(out_cfg->hooks_enabled);
    }
    if (out_cfg->has_mcp_pool) {
        coding_local_mcp_set_pool_enabled(out_cfg->mcp_pool);
    }
    if (out_cfg->has_mcp_lazy_startup) {
        coding_local_mcp_set_lazy_startup(out_cfg->mcp_lazy_startup);
    }
    pico_coding_config_apply_lsp_runtime(out_cfg);
    coding_subagent_set_limits(out_cfg->subagent_max_concurrent,
                               out_cfg->subagent_max_depth,
                               out_cfg->subagent_default_max_turns);
    coding_subagent_set_job_max_runtime(out_cfg->subagent_job_max_runtime_sec);
    coding_subagent_set_auto_mode(out_cfg->has_subagent_auto_mode
                                      ? coding_subagent_auto_mode_from_string(out_cfg->subagent_auto_mode)
                                      : CODING_SUBAGENT_AUTO_BALANCED);
    coding_context_set_overrides(out_cfg->personality,
                                 out_cfg->developer_instructions,
                                 out_cfg->model_instructions_file);
    coding_sandbox_set_default_network_access(out_cfg->has_sandbox_network
                                                  ? out_cfg->sandbox_network_access
                                                  : false);
    coding_context_set_doc_config((size_t)(out_cfg->project_doc_max_bytes > 0
                                               ? out_cfg->project_doc_max_bytes
                                               : 0),
                                  out_cfg->project_doc_fallback_filenames,
                                  out_cfg->project_doc_fallback_count);
    coding_context_set_verbosity(out_cfg->model_verbosity);
    if (opts->fast_mode) {
        snprintf(out_cfg->service_tier, sizeof(out_cfg->service_tier), "fast");
        out_cfg->origin_service_tier = PICO_CFG_ORIGIN_CLI;
    }
    coding_context_set_model_wire_opts(out_cfg->service_tier, out_cfg->model_reasoning_summary);
    coding_context_set_memories_config(out_cfg->has_memories_enabled ? out_cfg->memories_enabled : true,
                                       out_cfg->memories_max_bytes);
    pico_coding_config_apply_otel(out_cfg);
    if (out_cfg->web_search_mode[0]) {
        ai_web_search_set_mode(out_cfg->web_search_mode);
    }

    if (!opts->provider && out_cfg->provider[0]) {
        opts->provider = out_cfg->provider;
    }
    if (!opts->model && out_cfg->model[0]) {
        opts->model = out_cfg->model;
    }
    if (!opts->reasoning_effort && out_cfg->reasoning_effort[0]) {
        opts->reasoning_effort = out_cfg->reasoning_effort;
    }
    if (!opts->has_sandbox && out_cfg->has_sandbox) {
        opts->sandbox = out_cfg->sandbox;
    }
    if (!opts->has_approval && out_cfg->has_approval) {
        opts->approval = out_cfg->approval;
    }
    if (!opts->has_max_turns && out_cfg->max_turns > 0) {
        opts->max_turns = out_cfg->max_turns;
    }
    if (!opts->has_thinking && out_cfg->has_thinking) {
        opts->enable_thinking = out_cfg->enable_thinking;
    }
    if (!opts->has_web_search && out_cfg->has_web_search) {
        opts->enable_web_search = out_cfg->web_search;
    }
    if (opts->has_web_search) {
        if (opts->enable_web_search) {
            if (strcmp(out_cfg->web_search_mode, "cached") == 0) {
                ai_web_search_set_mode("cached");
            } else {
                ai_web_search_set_mode("live");
            }
        } else {
            ai_web_search_set_mode("disabled");
        }
    }
    /* Re-enforce administrator requirements after CLI flags and -c overrides */
    {
        pico_config_requirements_t* reqs =
            (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
        if (reqs) {
            if (pico_coding_requirements_load(reqs, opts->strict_config, cfg_err, sizeof(cfg_err)) != 0) {
                fprintf(stderr, "Config error: %s\n", cfg_err[0] ? cfg_err : "invalid requirements");
                free(reqs);
                return -1;
            }
            if (reqs->loaded) {
                if (!pico_coding_requirements_allows_sandbox(reqs, opts->sandbox)) {
                    if (opts->has_sandbox) {
                        fprintf(stderr,
                                "Config error: sandbox mode '%s' is disallowed by requirements (%s)\n",
                                ai_sandbox_mode_to_string(opts->sandbox),
                                reqs->source_path);
                        free(reqs);
                        return -1;
                    }
                    opts->sandbox = pico_coding_requirements_clamp_sandbox(reqs, opts->sandbox, NULL);
                }
                if (!pico_coding_requirements_allows_approval(reqs, opts->approval)) {
                    if (opts->has_approval) {
                        fprintf(stderr,
                                "Config error: approval policy '%s' is disallowed by requirements (%s)\n",
                                ai_approval_policy_to_string(opts->approval),
                                reqs->source_path);
                        free(reqs);
                        return -1;
                    }
                    opts->approval = pico_coding_requirements_clamp_approval(reqs, opts->approval, NULL);
                }
                const char* cur_ws_mode = opts->enable_web_search
                                              ? (strcmp(out_cfg->web_search_mode, "cached") == 0
                                                     ? "cached"
                                                     : "live")
                                              : "disabled";
                if (!pico_coding_requirements_allows_web_search(reqs, cur_ws_mode)) {
                    if (opts->has_web_search) {
                        fprintf(stderr,
                                "Config error: web_search mode '%s' is disallowed by requirements (%s)\n",
                                cur_ws_mode,
                                reqs->source_path);
                        free(reqs);
                        return -1;
                    }
                    char clamped_ws[16] = {0};
                    pico_coding_requirements_clamp_web_search(
                        reqs, cur_ws_mode, clamped_ws, sizeof(clamped_ws), NULL);
                    snprintf(out_cfg->web_search_mode, sizeof(out_cfg->web_search_mode), "%s", clamped_ws);
                    out_cfg->has_web_search = true;
                    out_cfg->web_search = (strcmp(clamped_ws, "disabled") != 0);
                    opts->enable_web_search = out_cfg->web_search;
                    ai_web_search_set_mode(clamped_ws);
                }
                if (out_cfg->has_sandbox_network &&
                    !pico_coding_requirements_allows_sandbox_network(
                        reqs, out_cfg->sandbox_network_access)) {
                    if (out_cfg->origin_sandbox_network == PICO_CFG_ORIGIN_CLI) {
                        fprintf(stderr,
                                "Config error: sandbox_network_access=true is disallowed by requirements (%s)\n",
                                reqs->source_path);
                        free(reqs);
                        return -1;
                    }
                    out_cfg->sandbox_network_access = false;
                    coding_sandbox_set_default_network_access(false);
                }
                (void)pico_coding_requirements_enforce_config(reqs, out_cfg, false, NULL, 0);
                coding_exec_policy_set_rules(out_cfg->exec_rules, out_cfg->exec_rule_count);
            }
            free(reqs);
        }
    }
    for (size_t i = 0;
         i < out_cfg->extra_writable_dir_count &&
         opts->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS;
         i++) {
        opts->extra_writable_dirs[opts->extra_writable_dir_count++] = out_cfg->extra_writable_dirs[i];
    }
    return 0;
}

char*
coding_cli_read_stdin_all(void)
{
    size_t cap = 4096;
    size_t len = 0;
    char*  buf = (char*)malloc(cap);
    if (!buf) {
        return NULL;
    }
    for (;;) {
        if (len + 1024 > cap) {
            cap *= 2;
            char* nb = (char*)realloc(buf, cap);
            if (!nb) {
                free(buf);
                return NULL;
            }
            buf = nb;
        }
        size_t n = fread(buf + len, 1, 1024, stdin);
        len += n;
        if (n < 1024) {
            break;
        }
    }
    buf[len] = '\0';
    return buf;
}

void
coding_cli_truncate_history_to(csilk_json_t** history_ptr, size_t keep_len)
{
    if (!history_ptr || !*history_ptr || !csilk_json_is_array(*history_ptr)) {
        return;
    }
    size_t n = csilk_json_array_size(*history_ptr);
    if (keep_len >= n) {
        return;
    }
    csilk_json_t* next = csilk_json_array();
    for (size_t i = 0; i < keep_len; i++) {
        csilk_json_t* item = csilk_json_array_get(*history_ptr, i);
        if (item) {
            csilk_json_array_append(next, csilk_json_copy(item));
        }
    }
    csilk_json_free(*history_ptr);
    *history_ptr = next;
}

void
coding_cli_pop_trailing_user_msg(csilk_json_t** history_ptr)
{
    if (!history_ptr || !*history_ptr || !csilk_json_is_array(*history_ptr)) {
        return;
    }
    size_t n = csilk_json_array_size(*history_ptr);
    if (n == 0) {
        return;
    }
    csilk_json_t* last = csilk_json_array_get(*history_ptr, n - 1);
    const char*   role = last ? csilk_json_get_string(last, "role") : NULL;
    if (role && strcmp(role, "user") == 0) {
        coding_cli_truncate_history_to(history_ptr, n - 1);
    }
}

void
coding_cli_shell_print_chunk(const char* stream, const char* chunk, void* udata)
{
    (void)udata;
    if (!chunk || !chunk[0]) {
        return;
    }
    FILE* out = (stream && strcmp(stream, "stderr") == 0) ? stderr : stdout;
    fputs(chunk, out);
    fflush(out);
}

void
coding_cli_plain_save_session(const char*          session_id,
                   const char*          workspace_root,
                   const char*          provider,
                   const char*          model,
                   ai_sandbox_mode_t    sandbox,
                   ai_approval_policy_t approval,
                   int                  total_tokens,
                   double               total_cost,
                   const csilk_json_t*  history)
{
    if (!history || csilk_json_array_size(history) == 0) {
        return;
    }
    pico_cli_session_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    snprintf(meta.id, sizeof(meta.id), "%s", session_id);
    snprintf(meta.workspace_root, sizeof(meta.workspace_root), "%s", workspace_root);
    snprintf(meta.provider, sizeof(meta.provider), "%s", provider ? provider : "");
    snprintf(meta.model, sizeof(meta.model), "%s", model ? model : "");
    meta.sandbox = sandbox;
    meta.approval = approval;
    meta.updated_at = (int64_t)time(NULL);
    meta.total_tokens = total_tokens;
    meta.total_cost = total_cost;
    pico_cli_session_save(&meta, history);
}

char*
coding_cli_read_file_text_simple(const char* path)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 0 || sz > 1024 * 1024) {
        fclose(fp);
        return NULL;
    }
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t got = sz > 0 ? fread(buf, 1, (size_t)sz, fp) : 0;
    fclose(fp);
    buf[got] = '\0';
    return buf;
}

int
coding_cli_write_output_file_atomic(const char* path, const char* content)
{
    if (!path || !path[0]) {
        return -1;
    }
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp-%ld", path, (long)getpid()) >= (int)sizeof(tmp)) {
        return -1;
    }
    FILE* fp = fopen(tmp, "wb");
    if (!fp) {
        return -1;
    }
    size_t len = content ? strlen(content) : 0;
    size_t w = len > 0 ? fwrite(content, 1, len, fp) : 0;
    if (fclose(fp) != 0 || w != len) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

bool
coding_cli_get_pico_home(char* out, size_t cap)
{
    const char* env_home = getenv("PICO_AGENT_HOME");
    if (env_home && env_home[0]) {
        return snprintf(out, cap, "%s", env_home) < (int)cap;
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        return snprintf(out, cap, "%s/.pico-agent", home) < (int)cap;
    }
    return false;
}

int
coding_cli_ensure_dir(const char* path)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) {
        return -1;
    }
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    return (mkdir(tmp, 0700) == 0 || errno == EEXIST) ? 0 : -1;
}
