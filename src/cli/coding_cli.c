#include "cli/coding_cli.h"
#include "cli/coding_config.h"
#include "cli/coding_session.h"
#include "cli/coding_tui.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/coding_bg_proc.h"
#include "services/ai/coding/coding_compact.h"
#include "services/ai/coding/coding_context.h"
#include "services/ai/coding/coding_hooks.h"
#include "services/ai/coding/coding_image.h"
#include "services/ai/coding/coding_local_mcp.h"
#include "services/ai/coding/coding_prompts.h"
#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/coding/coding_skills.h"
#include "services/ai/coding/coding_subagent.h"
#include "services/ai/coding/coding_types.h"
#include "services/ai/model/vision.h"
#include "services/ai/policy/permission.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/web_search_tool.h"
#include "services/ai/ai_tools.h"

#include <curl/curl.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static volatile bool g_cli_cancel = false;
static volatile bool g_cli_in_turn = false;

static void
cli_sigint_handler(int sig)
{
    (void)sig;
    g_cli_cancel = true;
}

static bool
file_readable(const char* path)
{
    return path && path[0] && access(path, R_OK) == 0;
}

static bool
shell_escape_single_quoted(const char* src, char* out, size_t cap)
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
    return 0;
}

void
pico_local_runtime_shutdown(void)
{
    coding_subagent_shutdown_all();
    coding_bg_proc_stop_all();
    coding_local_mcp_invalidate_cache();
    coding_hooks_clear();
    coding_exec_policy_clear_rules();
    coding_shell_env_policy_reset();
    ai_config_provider_shutdown();
    curl_global_cleanup();
}

typedef struct {
    const char*          cwd;
    ai_sandbox_mode_t    sandbox;
    bool                 has_sandbox;
    ai_approval_policy_t approval;
    bool                 has_approval;
    const char*          model;
    const char*          provider;
    const char*          reasoning_effort;
    const char*          config_path;
    const char*          profile;
    const char*          config_overrides[32];
    size_t               config_override_count;
    const char*          extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t               extra_writable_dir_count;
    const char*          resume_id;
    bool                 continue_latest;
    bool                 open_resume_picker;
    bool                 fork_session;
    bool                 ephemeral;
    int                  max_turns;
    bool                 has_max_turns;
    bool                 json_output;
    bool                 codex_events;
    bool                 enable_thinking;
    bool                 has_thinking;
    bool                 enable_web_search;
    bool                 has_web_search;
    const char*          image_paths[AI_VISION_MAX_IMAGES];
    size_t               image_count;
    const char*          color_mode;
    bool                 skip_git_repo_check;
    bool                 plain;
    bool                 verbose;
    bool                 help;
    const char*          output_last_message;
    const char*          output_schema_path;
    const char*          prompt;
} cli_opts_t;

static void
print_exec_usage(void)
{
    printf("Usage: pico-agent exec [resume --last|<id>] [options] <prompt>\n"
           "Options:\n"
           "  -C, --cd, --cwd <dir>  Workspace directory (default: .)\n"
           "  --add-dir <dir>        Add extra writable directory (repeatable)\n"
           "  -s, --sandbox <mode>   read-only | workspace-write | danger-full-access\n"
           "  -a, --approval <pol>   untrusted | on-request | on-failure | never\n"
           "  --full-auto            Shortcut: --sandbox workspace-write --approval on-request\n"
           "  --auto, --yolo         Shortcut: --sandbox workspace-write --approval never\n"
           "  --dangerously-bypass-approvals-and-sandbox\n"
           "                         Shortcut: --sandbox danger-full-access --approval never\n"
           "  --plan                 Shortcut: --sandbox read-only --approval on-request\n"
           "  -m, --model <name>     Override model name\n"
           "  --provider <id>        Override provider id\n"
           "  --effort <level>       Reasoning effort: auto | low | medium | high\n"
           "  -p, --profile <name>   Load named profile from config.json\n"
           "  -c <key=value>         Override config setting (repeatable)\n"
           "  --max-turns <n>        Max agent iterations (default: %d)\n"
           "  --config <path>        Path to ai.json config file\n"
           "  --ephemeral            Do not persist session to disk\n"
           "  -o, --output-last-message <file>\n"
           "                         Write final assistant message to file\n"
           "  --output-schema <file> Validate final response against JSON output requirement\n"
           "  --thinking             Enable reasoning/thinking output\n"
           "  --search               Enable web_search / fetch_webpage tools\n"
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

static void
print_cli_usage(void)
{
    printf("Usage: pico-agent cli [options] [initial prompt]\n"
           "Options:\n"
           "  -C, --cd, --cwd <dir>  Workspace directory (default: .)\n"
           "  --add-dir <dir>        Add extra writable directory (repeatable)\n"
           "  -s, --sandbox <mode>   read-only | workspace-write | danger-full-access\n"
           "  -a, --approval <pol>   untrusted | on-request | on-failure | never\n"
           "  --full-auto            Shortcut: --sandbox workspace-write --approval on-request\n"
           "  --auto, --yolo         Shortcut: --sandbox workspace-write --approval never\n"
           "  --dangerously-bypass-approvals-and-sandbox\n"
           "                         Shortcut: --sandbox danger-full-access --approval never\n"
           "  --plan                 Shortcut: --sandbox read-only --approval on-request\n"
           "  -m, --model <name>     Override model name\n"
           "  --provider <id>        Override provider id\n"
           "  --effort <level>       Reasoning effort: auto | low | medium | high\n"
           "  -p, --profile <name>   Load named profile from config.json\n"
           "  -c <key=value>         Override config setting (repeatable)\n"
           "  --max-turns <n>        Max agent iterations (default: %d)\n"
           "  --config <path>        Path to ai.json config file\n"
           "  --thinking             Enable reasoning/thinking output\n"
           "  --search               Enable web_search / fetch_webpage tools\n"
           "  -i, --image <path>     Attach image file for Vision analysis (repeatable, max 3)\n"
           "  --color <mode>         auto | always | never\n"
           "  --skip-git-repo-check  Allow running outside a git repository\n"
           "  --continue, -c         Resume latest session for this workspace\n"
           "  --resume <id>          Resume a specific session by ID or prefix\n"
           "  --ephemeral            Do not persist session to disk\n"
           "  --plain                Use line-oriented REPL instead of full-screen TUI\n"
           "  -v, --verbose          Show thinking, tool calls, diffs, and progress on stderr\n"
           "  --help                 Show this help message\n"
           "Commands:\n"
           "  /help /mode /cwd /sandbox /approval /model /provider /effort /thinking\n"
           "  /diff /undo /compact /status /sessions /resume /fork /skills /mcp /retry\n"
           "  /export /copy /init /clear /exit\n"
           "  !<cmd>                 Run shell command directly in workspace\n"
           "  @path / $skill         Attach file or local skill into prompt context\n",
           AI_CODING_DEFAULT_MAX_TURNS);
}

static int
parse_cli_opts(int argc, char** argv, cli_opts_t* opts, bool allow_positional)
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

static void
apply_layered_config(const char* ws_real, cli_opts_t* opts, pico_coding_config_t* out_cfg)
{
    pico_coding_config_load(ws_real, opts->profile, out_cfg);
    for (size_t i = 0; i < opts->config_override_count; i++) {
        if (pico_coding_config_apply_override(out_cfg, opts->config_overrides[i]) != 0) {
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
    coding_subagent_set_limits(out_cfg->subagent_max_concurrent,
                               out_cfg->subagent_max_depth,
                               out_cfg->subagent_default_max_turns);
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
    for (size_t i = 0;
         i < out_cfg->extra_writable_dir_count &&
         opts->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS;
         i++) {
        opts->extra_writable_dirs[opts->extra_writable_dir_count++] = out_cfg->extra_writable_dirs[i];
    }
}

typedef struct {
    bool               json_output;
    bool               codex_events;
    bool               verbose;
    bool               interactive_tty;
    bool               had_patch_success;
    const char*        workspace_root;
    pico_undo_stack_t* undo_stack;
    ai_runtime_stats_t last_stats;
    int                item_seq;
    char*              accumulated;
    size_t             acc_len;
    size_t             acc_cap;
    char*              thinking_acc;
    size_t             think_len;
    size_t             think_cap;
} cli_stream_state_t;

static bool g_cli_codex_events = false;
static bool g_cli_verbose = false;
static char g_cli_thread_id[64] = {0};

static const char*
codex_item_type_for_tool(const char* tool_name)
{
    if (!tool_name) {
        return "tool_call";
    }
    if (strcmp(tool_name, "shell_exec") == 0 || strcmp(tool_name, "shell_start") == 0 ||
        strcmp(tool_name, "run_checks") == 0) {
        return "command_execution";
    }
    if (strcmp(tool_name, "apply_patch") == 0) {
        return "file_change";
    }
    return "tool_call";
}

static void
emit_ndjson_event(const char* type, csilk_json_t* obj)
{
    csilk_json_add_string(obj, "type", type);
    size_t len = 0;
    char*  s = csilk_json_serialize(obj, &len);
    if (s) {
        fprintf(stdout, "%s\n", s);
        fflush(stdout);
        free(s);
    }
    csilk_json_free(obj);
}

static void
cli_acc_append(cli_stream_state_t* st, const char* chunk)
{
    if (!st || !chunk) {
        return;
    }
    size_t clen = strlen(chunk);
    if (st->acc_len + clen + 1 > st->acc_cap) {
        size_t ncap = st->acc_cap == 0 ? (clen + 1024) : (st->acc_cap * 2 + clen);
        char*  nb = (char*)realloc(st->accumulated, ncap);
        if (!nb) {
            return;
        }
        st->accumulated = nb;
        st->acc_cap = ncap;
    }
    memcpy(st->accumulated + st->acc_len, chunk, clen);
    st->acc_len += clen;
    st->accumulated[st->acc_len] = '\0';
}

static void
cli_on_text_chunk(const char* chunk, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    cli_acc_append(st, chunk);
    if (st->json_output) {
        if (st->codex_events) {
            return; /* Codex canonical events emit complete agent_message on turn end */
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "content", chunk ? chunk : "");
        emit_ndjson_event("delta", o);
    } else {
        fputs(chunk ? chunk : "", stdout);
        fflush(stdout);
    }
}

static void
cli_next_item_id(cli_stream_state_t* st, char* out, size_t cap)
{
    int seq = st ? st->item_seq++ : 0;
    snprintf(out, cap, "item_%d", seq);
}

static void
cli_think_append(cli_stream_state_t* st, const char* chunk)
{
    if (!st || !chunk) {
        return;
    }
    size_t clen = strlen(chunk);
    if (st->think_len + clen + 1 > st->think_cap) {
        size_t ncap = st->think_cap == 0 ? (clen + 1024) : (st->think_cap * 2 + clen);
        char*  nb = (char*)realloc(st->thinking_acc, ncap);
        if (!nb) {
            return;
        }
        st->thinking_acc = nb;
        st->think_cap = ncap;
    }
    memcpy(st->thinking_acc + st->think_len, chunk, clen);
    st->think_len += clen;
    st->thinking_acc[st->think_len] = '\0';
}

static void
cli_on_thinking_chunk(const char* chunk, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->json_output) {
        if (st->codex_events) {
            cli_think_append(st, chunk);
            return;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "content", chunk ? chunk : "");
        emit_ndjson_event("thinking", o);
    } else if (st->verbose) {
        fprintf(stderr, "%s", chunk ? chunk : "");
        fflush(stderr);
    }
}

static void
cli_add_codex_tool_started_fields(csilk_json_t* item, const char* name, const char* args_json)
{
    const char* itype = codex_item_type_for_tool(name);
    csilk_json_t* parsed = (args_json && args_json[0]) ? csilk_json_parse(args_json) : NULL;
    if (strcmp(itype, "command_execution") == 0) {
        const char* cmd = (parsed && csilk_json_is_object(parsed))
                              ? csilk_json_get_string(parsed, "command")
                              : NULL;
        csilk_json_add_string(item, "command", cmd ? cmd : "");
        csilk_json_add_string(item, "aggregated_output", "");
    } else if (strcmp(itype, "file_change") == 0) {
        csilk_json_t* changes = csilk_json_array();
        if (parsed && csilk_json_is_object(parsed)) {
            const char* path = csilk_json_get_string(parsed, "path");
            if (path && path[0]) {
                csilk_json_t* ch = csilk_json_object();
                csilk_json_add_string(ch, "path", path);
                const bool del = csilk_json_get_bool(parsed, "delete");
                csilk_json_add_string(ch, "kind", del ? "delete" : "update");
                csilk_json_array_append(changes, ch);
            }
        }
        csilk_json_add_object(item, "changes", changes);
    } else {
        csilk_json_add_string(item, "name", name ? name : "");
        csilk_json_add_string(item, "arguments", args_json ? args_json : "");
    }
    csilk_json_free(parsed);
}

static void
cli_on_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->undo_stack && st->workspace_root && name && strcmp(name, "apply_patch") == 0 &&
        args_json && args_json[0]) {
        pico_undo_snapshot_apply_patch_args(st->undo_stack, st->workspace_root, args_json);
    }

    if (st->json_output) {
        if (st->codex_events) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_t* item = csilk_json_object();
            char          item_id[64];
            if (id && id[0]) {
                snprintf(item_id, sizeof(item_id), "%s", id);
            } else {
                cli_next_item_id(st, item_id, sizeof(item_id));
            }
            csilk_json_add_string(item, "id", item_id);
            csilk_json_add_string(item, "type", codex_item_type_for_tool(name));
            cli_add_codex_tool_started_fields(item, name, args_json);
            csilk_json_add_string(item, "status", "in_progress");
            csilk_json_add_object(o, "item", item);
            emit_ndjson_event("item.started", o);
        } else {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "id", id ? id : "");
            csilk_json_add_string(o, "name", name ? name : "");
            csilk_json_add_string(o, "arguments", args_json ? args_json : "");
            emit_ndjson_event("tool_call", o);
        }
    } else if (st->verbose) {
        char summary[512];
        pico_cli_format_tool_call(name, args_json, summary, sizeof(summary));
        fprintf(stderr, "\n[tool] %s %s\n", name ? name : "", summary);
        fflush(stderr);
    }
}

static void
cli_on_tool_output_chunk(const char* call_id, const char* stream, const char* chunk, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->json_output) {
        if (st->codex_events) {
            return;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "call_id", call_id ? call_id : "");
        csilk_json_add_string(o, "stream", stream ? stream : "stdout");
        csilk_json_add_string(o, "chunk", chunk ? chunk : "");
        emit_ndjson_event("tool_output", o);
    } else if (st->verbose && chunk && chunk[0]) {
        fputs(chunk, stderr);
        fflush(stderr);
    }
}

static void
cli_on_file_diff(const char* call_id, const char* path, const char* diff_text, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->json_output) {
        if (st->codex_events) {
            return;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "call_id", call_id ? call_id : "");
        csilk_json_add_string(o, "path", path ? path : "");
        csilk_json_add_string(o, "diff", diff_text ? diff_text : "");
        emit_ndjson_event("tool_diff", o);
    } else if (st->verbose && diff_text && diff_text[0]) {
        fprintf(stderr, "\n[diff %s]\n%s\n", path ? path : "", diff_text);
        fflush(stderr);
    }
}

static void
cli_on_plan_update(const char* call_id, const char* plan_json, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (!plan_json || !plan_json[0]) {
        return;
    }
    if (st->json_output) {
        if (st->codex_events) {
            csilk_json_t* parsed = csilk_json_parse(plan_json);
            csilk_json_t* items = csilk_json_array();
            if (parsed && csilk_json_is_object(parsed)) {
                const csilk_json_t* arr = csilk_json_get_array(parsed, "plan");
                if (arr) {
                    size_t n = csilk_json_array_size(arr);
                    for (size_t i = 0; i < n; i++) {
                        const csilk_json_t* it = csilk_json_array_get(arr, i);
                        const char* step = it ? csilk_json_get_string(it, "step") : "";
                        const char* status = it ? csilk_json_get_string(it, "status") : "";
                        csilk_json_t* ti = csilk_json_object();
                        csilk_json_add_string(ti, "text", step ? step : "");
                        csilk_json_add_bool(ti, "completed",
                                            status && strcmp(status, "completed") == 0);
                        csilk_json_array_append(items, ti);
                    }
                }
            }
            csilk_json_free(parsed);
            csilk_json_t* o = csilk_json_object();
            csilk_json_t* item = csilk_json_object();
            char item_id[64];
            if (call_id && call_id[0]) {
                snprintf(item_id, sizeof(item_id), "%s", call_id);
            } else {
                cli_next_item_id(st, item_id, sizeof(item_id));
            }
            csilk_json_add_string(item, "id", item_id);
            csilk_json_add_string(item, "type", "todo_list");
            csilk_json_add_object(item, "items", items);
            csilk_json_add_object(o, "item", item);
            emit_ndjson_event("item.completed", o);
            return;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "call_id", call_id ? call_id : "");
        csilk_json_t* parsed = csilk_json_parse(plan_json);
        if (parsed) {
            csilk_json_add_object(o, "plan", parsed);
        } else {
            csilk_json_add_string(o, "plan", plan_json);
        }
        emit_ndjson_event("plan_update", o);
    } else if (st->verbose) {
        csilk_json_t* parsed = csilk_json_parse(plan_json);
        if (parsed && csilk_json_is_object(parsed)) {
            const char*         expl = csilk_json_get_string(parsed, "explanation");
            const csilk_json_t* arr = csilk_json_get_array(parsed, "plan");
            fprintf(stderr, "\n[plan]%s%s\n", (expl && expl[0]) ? " " : "", expl ? expl : "");
            if (arr) {
                size_t n = csilk_json_array_size(arr);
                for (size_t i = 0; i < n; i++) {
                    const csilk_json_t* it = csilk_json_array_get(arr, i);
                    const char*         step = it ? csilk_json_get_string(it, "step") : "";
                    const char*         status = it ? csilk_json_get_string(it, "status") : "";
                    const char*         mark = (status && strcmp(status, "completed") == 0)
                                                   ? "[x]"
                                                   : ((status && strcmp(status, "in_progress") == 0)
                                                          ? "[~]"
                                                          : "[ ]");
                    fprintf(stderr, "  %s %s\n", mark, step ? step : "");
                }
            }
            fflush(stderr);
        }
        csilk_json_free(parsed);
    }
}

static void
cli_on_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    char                summary[256];
    bool                is_err = false;
    pico_cli_format_tool_result(name, result_json, summary, sizeof(summary), &is_err);
    if (name && strcmp(name, "apply_patch") == 0 && !is_err) {
        st->had_patch_success = true;
    }
    if (st->json_output) {
        if (st->codex_events) {
            const char*   itype = codex_item_type_for_tool(name);
            csilk_json_t* parsed = (result_json && result_json[0]) ? csilk_json_parse(result_json) : NULL;
            csilk_json_t* o = csilk_json_object();
            csilk_json_t* item = csilk_json_object();
            char          item_id[64];
            if (id && id[0]) {
                snprintf(item_id, sizeof(item_id), "%s", id);
            } else {
                cli_next_item_id(st, item_id, sizeof(item_id));
            }
            csilk_json_add_string(item, "id", item_id);
            csilk_json_add_string(item, "type", itype);
            if (strcmp(itype, "command_execution") == 0) {
                const char* cmd = (parsed && csilk_json_is_object(parsed))
                                      ? csilk_json_get_string(parsed, "command")
                                      : NULL;
                const char* out_s = NULL;
                if (parsed && csilk_json_is_object(parsed)) {
                    out_s = csilk_json_get_string(parsed, "stdout");
                    if (!out_s || !out_s[0]) {
                        out_s = csilk_json_get_string(parsed, "output");
                    }
                    if (!out_s || !out_s[0]) {
                        out_s = csilk_json_get_string(parsed, "stderr");
                    }
                }
                int exit_code = is_err ? 1 : 0;
                if (parsed && csilk_json_is_object(parsed) &&
                    csilk_json_get(parsed, "exit_code") != NULL) {
                    exit_code = (int)csilk_json_get_number(parsed, "exit_code");
                }
                csilk_json_add_string(item, "command", cmd ? cmd : "");
                csilk_json_add_string(item, "aggregated_output", out_s ? out_s : summary);
                csilk_json_add_number(item, "exit_code", (double)exit_code);
            } else if (strcmp(itype, "file_change") == 0) {
                csilk_json_t* changes = csilk_json_array();
                if (parsed && csilk_json_is_object(parsed)) {
                    const csilk_json_t* files = csilk_json_get_array(parsed, "files");
                    if (files) {
                        size_t nf = csilk_json_array_size(files);
                        for (size_t i = 0; i < nf; i++) {
                            const csilk_json_t* f = csilk_json_array_get(files, i);
                            if (!f) {
                                continue;
                            }
                            csilk_json_t* ch = csilk_json_object();
                            const char* fp = csilk_json_get_string(f, "path");
                            const char* fk = csilk_json_get_string(f, "action");
                            if (!fk || !fk[0]) {
                                fk = csilk_json_get_string(f, "kind");
                            }
                            csilk_json_add_string(ch, "path", fp ? fp : "");
                            csilk_json_add_string(ch, "kind", fk && fk[0] ? fk : "update");
                            csilk_json_array_append(changes, ch);
                        }
                    } else {
                        const char* fp = csilk_json_get_string(parsed, "path");
                        if (fp && fp[0]) {
                            csilk_json_t* ch = csilk_json_object();
                            csilk_json_add_string(ch, "path", fp);
                            bool del = csilk_json_get_bool(parsed, "deleted");
                            bool cre = csilk_json_get_bool(parsed, "created");
                            csilk_json_add_string(ch, "kind", del ? "delete" : (cre ? "add" : "update"));
                            csilk_json_array_append(changes, ch);
                        }
                    }
                }
                csilk_json_add_object(item, "changes", changes);
            } else {
                csilk_json_add_string(item, "name", name ? name : "");
                csilk_json_add_string(item, "output", summary);
            }
            csilk_json_add_string(item, "status", is_err ? "failed" : "completed");
            csilk_json_add_object(o, "item", item);
            emit_ndjson_event("item.completed", o);
            csilk_json_free(parsed);
        } else {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "id", id ? id : "");
            csilk_json_add_string(o, "name", name ? name : "");
            csilk_json_add_string(o, "result", result_json ? result_json : "");
            emit_ndjson_event("tool_result", o);
        }
    } else if (is_err || st->verbose) {
        fprintf(stderr,
                "[%s] %s: %s\n",
                is_err ? "fail" : "done",
                name ? name : "",
                summary);
        fflush(stderr);
    }
}

static int
cli_on_approval_request(const ai_approval_request_t* req,
                        ai_approval_decision_t*      out_decision,
                        char*                        out_feedback,
                        size_t                       feedback_cap,
                        void*                        udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (!st->interactive_tty) {
        *out_decision = AI_APPROVAL_DENY;
        if (out_feedback && feedback_cap > 0) {
            snprintf(out_feedback,
                     feedback_cap,
                     "No interactive TTY available; re-run with --approval never to auto-approve.");
        }
        return 0;
    }

    FILE* tty_in = fopen("/dev/tty", "r");
    FILE* tty_out = fopen("/dev/tty", "w");
    if (!tty_in || !tty_out) {
        if (tty_in) {
            fclose(tty_in);
        }
        if (tty_out) {
            fclose(tty_out);
        }
        *out_decision = AI_APPROVAL_DENY;
        return 0;
    }

    fprintf(tty_out, "\n[APPROVAL REQUIRED] %s\n", req->summary);
    fprintf(tty_out, "  reason: %s\n", req->reason);
    if (req->command[0]) {
        fprintf(tty_out, "  command: %s\n", req->command);
    }
    if (req->path[0]) {
        fprintf(tty_out, "  path: %s\n", req->path);
    }
    if (req->diff_preview[0]) {
        fprintf(tty_out, "  preview:\n%s\n", req->diff_preview);
    }
    fprintf(tty_out, "Allow? [a] once / [s] session / [d] deny: ");
    fflush(tty_out);

    char line[512] = {0};
    if (!fgets(line, sizeof(line), tty_in)) {
        *out_decision = AI_APPROVAL_DENY;
    } else if (line[0] == 'a' || line[0] == 'A' || line[0] == 'y' || line[0] == 'Y') {
        *out_decision = AI_APPROVAL_ALLOW_ONCE;
    } else if (line[0] == 's' || line[0] == 'S') {
        *out_decision = AI_APPROVAL_ALLOW_SESSION;
    } else {
        *out_decision = AI_APPROVAL_DENY;
        if (out_feedback && feedback_cap > 0) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
                line[--len] = '\0';
            }
            if (len > 1 && (line[0] == 'd' || line[0] == 'D') && line[1] == ' ') {
                snprintf(out_feedback, feedback_cap, "%s", line + 2);
            } else {
                snprintf(out_feedback, feedback_cap, "Denied by user");
            }
        }
    }
    fclose(tty_in);
    fclose(tty_out);
    return 0;
}

static void
cli_on_compact(const char* trigger,
               const char* strategy,
               size_t      messages_compacted,
               size_t      tokens_before,
               size_t      tokens_after,
               const char* summary,
               void*       udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->json_output) {
        if (st->codex_events) {
            return;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "trigger", trigger ? trigger : "mid_turn");
        csilk_json_add_string(o, "strategy", strategy ? strategy : "heuristic");
        csilk_json_add_number(o, "messages_compacted", (double)messages_compacted);
        csilk_json_add_number(o, "tokens_before", (double)tokens_before);
        csilk_json_add_number(o, "tokens_after", (double)tokens_after);
        if (summary && summary[0]) {
            csilk_json_add_string(o, "summary", summary);
        }
        emit_ndjson_event("session.compacted", o);
    } else if (st->verbose) {
        fprintf(stderr,
                "\n[compact:%s/%s] %zu %s (~%zu -> ~%zu est. tokens)\n",
                (trigger && trigger[0]) ? trigger : "mid_turn",
                (strategy && strategy[0]) ? strategy : "heuristic",
                messages_compacted,
                (strategy && strcmp(strategy, "micro") == 0) ? "tool output(s) pruned" : "message(s) compacted",
                tokens_before,
                tokens_after);
        fflush(stderr);
    }
}

static void
cli_on_retry(int attempt, int max_retries, int delay_ms, const char* reason, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->json_output) {
        if (st->codex_events) {
            return;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_number(o, "attempt", (double)attempt);
        csilk_json_add_number(o, "max_retries", (double)max_retries);
        csilk_json_add_number(o, "delay_ms", (double)delay_ms);
        csilk_json_add_string(o, "reason", reason ? reason : "");
        emit_ndjson_event("turn.retry", o);
    } else if (st->verbose) {
        fprintf(stderr,
                "\n[retry %d/%d] waiting %.1fs: %s\n",
                attempt,
                max_retries,
                (double)delay_ms / 1000.0,
                (reason && reason[0]) ? reason : "transient error");
        fflush(stderr);
    }
}

static void
cli_on_error(const ai_runtime_status_t* status, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    const char* msg = (status && status->detail[0])
                          ? status->detail
                          : ((status && status->message[0]) ? status->message : "error");
    if (st->json_output) {
        if (st->codex_events) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_t* err = csilk_json_object();
            csilk_json_add_string(err, "message", msg);
            csilk_json_add_object(o, "error", err);
            emit_ndjson_event("turn.failed", o);
        } else {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_number(o, "code", status ? (double)status->code : -1);
            csilk_json_add_string(o, "message", msg);
            emit_ndjson_event("error", o);
        }
    } else {
        fprintf(stderr, "\n[error] %s\n", msg);
        fflush(stderr);
    }
}

static void
cli_on_done(const ai_runtime_stats_t* stats, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (stats) {
        st->last_stats = *stats;
    }
    if (st->json_output) {
        if (st->codex_events) {
            if (st->thinking_acc && st->thinking_acc[0]) {
                csilk_json_t* ro = csilk_json_object();
                csilk_json_t* ritem = csilk_json_object();
                char          rid[64];
                cli_next_item_id(st, rid, sizeof(rid));
                csilk_json_add_string(ritem, "id", rid);
                csilk_json_add_string(ritem, "type", "reasoning");
                csilk_json_add_string(ritem, "text", st->thinking_acc);
                csilk_json_add_object(ro, "item", ritem);
                emit_ndjson_event("item.completed", ro);
            }
            if (st->accumulated && st->accumulated[0]) {
                csilk_json_t* mo = csilk_json_object();
                csilk_json_t* item = csilk_json_object();
                char          mid[64];
                cli_next_item_id(st, mid, sizeof(mid));
                csilk_json_add_string(item, "id", mid);
                csilk_json_add_string(item, "type", "agent_message");
                csilk_json_add_string(item, "text", st->accumulated);
                csilk_json_add_object(mo, "item", item);
                emit_ndjson_event("item.completed", mo);
            }
            csilk_json_t* o = csilk_json_object();
            csilk_json_t* usage = csilk_json_object();
            csilk_json_add_number(usage, "input_tokens", stats ? (double)stats->prompt_tokens : 0);
            csilk_json_add_number(usage, "cached_input_tokens", 0);
            csilk_json_add_number(usage, "output_tokens", stats ? (double)stats->completion_tokens : 0);
            csilk_json_add_number(usage, "total_tokens", stats ? (double)stats->total_tokens : 0);
            csilk_json_add_object(o, "usage", usage);
            emit_ndjson_event("turn.completed", o);
        } else {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "finish_reason", stats ? stats->finish_reason : "stop");
            csilk_json_add_number(o, "iterations", stats ? (double)stats->iterations_done : 0);
            csilk_json_add_number(o, "tool_calls", stats ? (double)stats->tool_calls_count : 0);
            csilk_json_add_number(o, "total_tokens", stats ? (double)stats->total_tokens : 0);
            csilk_json_add_number(o, "prompt_tokens", stats ? (double)stats->prompt_tokens : 0);
            csilk_json_add_number(o, "completion_tokens", stats ? (double)stats->completion_tokens : 0);
            csilk_json_add_number(o, "cost_usd", stats ? stats->total_cost : 0.0);
            csilk_json_add_number(o, "elapsed_ms", stats ? (double)stats->elapsed_ms : 0);
            emit_ndjson_event("done", o);
        }
    } else {
        fprintf(stdout, "\n");
        fflush(stdout);
    }
}

static char*
read_stdin_all(void)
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

static void
truncate_history_to(csilk_json_t** history_ptr, size_t keep_len)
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

static void
pop_trailing_user_msg(csilk_json_t** history_ptr)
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
        truncate_history_to(history_ptr, n - 1);
    }
}

static int
run_single_turn(const char*                  workspace_root,
                const char* const*           extra_writable_dirs,
                size_t                       extra_writable_dir_count,
                ai_sandbox_mode_t            sandbox,
                ai_approval_policy_t         approval,
                const char*                  provider,
                const char*                  model,
                const char*                  reasoning_effort,
                int                          max_turns,
                bool                         enable_thinking,
                bool                         enable_web_search,
                const char* const*           image_paths,
                size_t                       image_count,
                bool                         json_output,
                ai_approval_session_cache_t* approval_cache,
                pico_undo_stack_t*           undo_stack,
                csilk_json_t**               history_ptr,
                const char*                  prompt,
                bool                         interactive_tty,
                ai_runtime_stats_t*          out_stats,
                char**                       out_last_message)
{
    if (out_last_message) {
        *out_last_message = NULL;
    }
    csilk_json_t* history = *history_ptr;
    char          pr_name[128] = {0};
    char          pr_err[256] = {0};
    char*         pr_expanded = coding_prompts_expand(
        workspace_root, prompt, pr_name, sizeof(pr_name), pr_err, sizeof(pr_err));
    if (pr_err[0]) {
        fprintf(stderr, "Error: %s\n", pr_err);
        return 1;
    }
    const char* eff_prompt = pr_expanded ? pr_expanded : prompt;
    if (pr_name[0] && !json_output) {
        fprintf(stderr, "[prompt] /prompts:%s\n", pr_name);
        fflush(stderr);
    }
    char  attached[512] = {0};
    char* expanded_prompt =
        pico_cli_expand_at_mentions(workspace_root, eff_prompt, attached, sizeof(attached));
    free(pr_expanded);
    if (!expanded_prompt) {
        expanded_prompt = strdup(prompt);
    }
    char  sk_attached[256] = {0};
    char* expanded_sk = coding_skills_expand_dollar_mentions(
        workspace_root, expanded_prompt, sk_attached, sizeof(sk_attached));
    if (expanded_sk) {
        free(expanded_prompt);
        expanded_prompt = expanded_sk;
    }
    if (image_paths && image_count > 0) {
        char        resolved_imgs[AI_VISION_MAX_IMAGES][PATH_MAX];
        const char* img_ptrs[AI_VISION_MAX_IMAGES];
        size_t      ok_cnt = 0;
        for (size_t i = 0; i < image_count && i < AI_VISION_MAX_IMAGES; i++) {
            char ierr[256] = {0};
            if (coding_resolve_path_ex(workspace_root,
                                       extra_writable_dirs,
                                       extra_writable_dir_count,
                                       image_paths[i],
                                       false,
                                       true,
                                       false,
                                       resolved_imgs[ok_cnt],
                                       PATH_MAX,
                                       ierr,
                                       sizeof(ierr)) != 0) {
                fprintf(stderr, "Error: image path invalid (%s): %s\n", image_paths[i], ierr);
                free(expanded_prompt);
                return 1;
            }
            img_ptrs[ok_cnt] = resolved_imgs[ok_cnt];
            ok_cnt++;
        }
        char* img_analysis = NULL;
        char  verr[256] = {0};
        if (coding_image_analyze_files(img_ptrs,
                                       ok_cnt,
                                       "Describe these image(s) carefully for a software engineering task, transcribing relevant text, errors, and UI layout.",
                                       provider,
                                       model,
                                       &img_analysis,
                                       verr,
                                       sizeof(verr)) != 0) {
            fprintf(stderr, "Error: failed to analyze image(s): %s\n", verr[0] ? verr : "vision error");
            free(img_analysis);
            free(expanded_prompt);
            return 1;
        }
        if (img_analysis && img_analysis[0]) {
            size_t need = strlen(img_analysis) + strlen(expanded_prompt) + 64;
            char*  with_img = (char*)malloc(need);
            if (with_img) {
                snprintf(with_img,
                         need,
                         "[ATTACHED IMAGES ANALYSIS]\n%s\n\n%s",
                         img_analysis,
                         expanded_prompt);
                free(expanded_prompt);
                expanded_prompt = with_img;
            }
        }
        free(img_analysis);
    }
    if (attached[0] && !json_output) {
        fprintf(stderr, "[context] attached: %s\n", attached);
        fflush(stderr);
    }
    if (sk_attached[0] && !json_output) {
        fprintf(stderr, "[skill] invoked: %s\n", sk_attached);
        fflush(stderr);
    }

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    rctx.user_id = 1;
    rctx.session_id = 0;
    rctx.enable_coding_tools = true;
    rctx.enable_web_search = enable_web_search;
    {
        pico_coding_config_t scfg;
        pico_coding_config_load(workspace_root, NULL, &scfg);
        rctx.context_window = coding_compact_resolve_context_window_for_model(
            scfg.context_window, (model && model[0]) ? model : scfg.model);
        rctx.auto_compact_pct = scfg.auto_compact_pct;
        if (g_cli_thread_id[0]) {
            snprintf(rctx.compact_session_id, sizeof(rctx.compact_session_id), "%s", g_cli_thread_id);
        }
        if (scfg.has_subagents_enabled && !scfg.subagents_enabled) {
            snprintf(rctx.disallowed_tools,
                     sizeof(rctx.disallowed_tools),
                     "delegate_task,spawn_agent,send_to_agent,wait_agent,list_agents,close_agent");
        }
        if (scfg.has_subagent_auto_mode) {
            snprintf(rctx.subagent_auto_mode,
                     sizeof(rctx.subagent_auto_mode),
                     "%s",
                     scfg.subagent_auto_mode);
        }
    }
    snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", workspace_root);
    for (size_t ei = 0;
         ei < extra_writable_dir_count && ei < AI_MAX_EXTRA_WRITABLE_DIRS;
         ei++) {
        if (extra_writable_dirs && extra_writable_dirs[ei] && extra_writable_dirs[ei][0]) {
            snprintf(rctx.extra_writable_dirs[rctx.extra_writable_dir_count++],
                     sizeof(rctx.extra_writable_dirs[0]),
                     "%s",
                     extra_writable_dirs[ei]);
        }
    }
    rctx.sandbox_mode = sandbox;
    rctx.approval_policy = approval;
    rctx.approval_cache = approval_cache;
    rctx.limits.max_iterations = max_turns;
    rctx.limits.token_budget = 0;
    rctx.limits.tool_budget = max_turns * 6 > 120 ? max_turns * 6 : 120;
    rctx.cancel_token = &g_cli_cancel;
    if (provider && provider[0]) {
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "%s", provider);
    }
    if (model && model[0]) {
        snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", model);
    }
    if (reasoning_effort && reasoning_effort[0] && strcmp(reasoning_effort, "auto") != 0) {
        snprintf(rctx.reasoning_effort, sizeof(rctx.reasoning_effort), "%s", reasoning_effort);
    }
    if (enable_thinking) {
        rctx.has_enable_thinking = true;
        rctx.enable_thinking = true;
    }

    if (undo_stack) {
        pico_undo_begin_turn_git(
            undo_stack, csilk_json_array_size(history), prompt, workspace_root);
    }

    csilk_json_t* user_msg = csilk_json_object();
    csilk_json_add_string(user_msg, "role", "user");
    csilk_json_add_string(user_msg, "content", expanded_prompt ? expanded_prompt : prompt);
    csilk_json_array_append(history, user_msg);
    free(expanded_prompt);

    csilk_json_free(rctx.messages);
    rctx.messages = csilk_json_copy(history);

    cli_stream_state_t st = {
        .json_output = json_output,
        .codex_events = json_output && g_cli_codex_events,
        .verbose = g_cli_verbose,
        .interactive_tty = interactive_tty,
        .had_patch_success = false,
        .workspace_root = workspace_root,
        .undo_stack = undo_stack,
        .accumulated = NULL,
        .acc_len = 0,
        .acc_cap = 0,
    };
    memset(&st.last_stats, 0, sizeof(st.last_stats));
    if (st.codex_events) {
        csilk_json_t* th = csilk_json_object();
        csilk_json_add_string(th, "thread_id", g_cli_thread_id[0] ? g_cli_thread_id : "ephemeral");
        emit_ndjson_event("thread.started", th);
        emit_ndjson_event("turn.started", csilk_json_object());
    }

    ai_runtime_callbacks_t cbs = {
        .on_text_chunk = cli_on_text_chunk,
        .on_thinking_chunk = cli_on_thinking_chunk,
        .on_tool_call = cli_on_tool_call,
        .on_tool_result = cli_on_tool_result,
        .on_error = cli_on_error,
        .on_retry = cli_on_retry,
        .on_done = cli_on_done,
        .on_tool_output_chunk = cli_on_tool_output_chunk,
        .on_approval_request = cli_on_approval_request,
        .on_file_diff = cli_on_file_diff,
        .on_plan_update = cli_on_plan_update,
        .on_compact = cli_on_compact,
    };

    g_cli_cancel = false;
    g_cli_in_turn = true;
    ai_runtime_status_t status = ai_runtime_execute_stream(NULL, &rctx, &cbs, &st);
    g_cli_in_turn = false;

    if (undo_stack) {
        if (st.had_patch_success) {
            pico_undo_mark_mutation(undo_stack);
        }
        pico_undo_commit_turn(undo_stack);
    }

    if (st.accumulated && st.accumulated[0]) {
        csilk_json_t* asst_msg = csilk_json_object();
        csilk_json_add_string(asst_msg, "role", "assistant");
        csilk_json_add_string(asst_msg, "content", st.accumulated);
        csilk_json_array_append(history, asst_msg);
        if (out_last_message) {
            *out_last_message = strdup(st.accumulated);
        }
    } else if (status.code != AI_RUNTIME_ERR_OK) {
        pop_trailing_user_msg(history_ptr);
    }

    if (out_stats) {
        *out_stats = rctx.stats;
    }

    free(st.accumulated);
    free(st.thinking_acc);
    ai_runtime_context_free(&rctx);
    return (status.code == AI_RUNTIME_ERR_OK) ? 0 : 1;
}

static void
shell_print_chunk(const char* stream, const char* chunk, void* udata)
{
    (void)udata;
    if (!chunk || !chunk[0]) {
        return;
    }
    FILE* out = (stream && strcmp(stream, "stderr") == 0) ? stderr : stdout;
    fputs(chunk, out);
    fflush(out);
}

static void
plain_save_session(const char*          session_id,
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

static char*
read_file_text_simple(const char* path)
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

static bool
json_type_matches(const csilk_json_t* val, const char* type_name)
{
    if (!val || !type_name) {
        return false;
    }
    if (strcmp(type_name, "object") == 0) {
        return csilk_json_is_object(val);
    }
    if (strcmp(type_name, "array") == 0) {
        return csilk_json_is_array(val);
    }
    if (strcmp(type_name, "string") == 0) {
        return csilk_json_is_string(val);
    }
    if (strcmp(type_name, "number") == 0) {
        return csilk_json_is_number(val);
    }
    if (strcmp(type_name, "integer") == 0) {
        if (!csilk_json_is_number(val)) {
            return false;
        }
        double d = csilk_json_number_value(val);
        return isfinite(d) && floor(d) == d;
    }
    if (strcmp(type_name, "boolean") == 0) {
        return csilk_json_is_bool(val);
    }
    if (strcmp(type_name, "null") == 0) {
        return csilk_json_is_null(val);
    }
    return true;
}

static bool
validate_json_node(const csilk_json_t* val,
                   const csilk_json_t* schema,
                   const char*         path,
                   int                 depth,
                   char*               err_buf,
                   size_t              err_cap)
{
    if (!schema || !csilk_json_is_object(schema)) {
        return true;
    }
    if (depth > 32) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "%s: schema nesting depth exceeded", path);
        }
        return false;
    }

    const csilk_json_t* type_node = csilk_json_get(schema, "type");
    if (type_node) {
        bool ok = false;
        if (csilk_json_is_string(type_node)) {
            ok = json_type_matches(val, csilk_json_string_value(type_node));
        } else if (csilk_json_is_array(type_node)) {
            size_t tn = csilk_json_array_size(type_node);
            for (size_t i = 0; i < tn; i++) {
                const char* t = csilk_json_string_value(csilk_json_array_get(type_node, i));
                if (t && json_type_matches(val, t)) {
                    ok = true;
                    break;
                }
            }
        }
        if (!ok) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: value does not match expected type", path);
            }
            return false;
        }
    }

    const csilk_json_t* enum_node = csilk_json_get_array(schema, "enum");
    if (enum_node && csilk_json_is_array(enum_node)) {
        char*  vser = csilk_json_serialize(val, NULL);
        bool   matched = false;
        size_t en = csilk_json_array_size(enum_node);
        for (size_t i = 0; i < en; i++) {
            const csilk_json_t* cand = csilk_json_array_get(enum_node, i);
            char*               cser = cand ? csilk_json_serialize(cand, NULL) : NULL;
            if (vser && cser && strcmp(vser, cser) == 0) {
                matched = true;
                free(cser);
                break;
            }
            free(cser);
        }
        free(vser);
        if (!matched) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: value is not in enum", path);
            }
            return false;
        }
    }

    if (csilk_json_is_string(val)) {
        const char*         s = csilk_json_string_value(val);
        size_t              slen = s ? strlen(s) : 0;
        const csilk_json_t* minl = csilk_json_get(schema, "minLength");
        const csilk_json_t* maxl = csilk_json_get(schema, "maxLength");
        if (minl && csilk_json_is_number(minl) && (double)slen < csilk_json_number_value(minl)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: string shorter than minLength", path);
            }
            return false;
        }
        if (maxl && csilk_json_is_number(maxl) && (double)slen > csilk_json_number_value(maxl)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: string longer than maxLength", path);
            }
            return false;
        }
    }

    if (csilk_json_is_number(val)) {
        double              d = csilk_json_number_value(val);
        const csilk_json_t* minv = csilk_json_get(schema, "minimum");
        const csilk_json_t* maxv = csilk_json_get(schema, "maximum");
        if (minv && csilk_json_is_number(minv) && d < csilk_json_number_value(minv)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: number less than minimum", path);
            }
            return false;
        }
        if (maxv && csilk_json_is_number(maxv) && d > csilk_json_number_value(maxv)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: number greater than maximum", path);
            }
            return false;
        }
    }

    if (csilk_json_is_array(val)) {
        size_t              an = csilk_json_array_size(val);
        const csilk_json_t* mini = csilk_json_get(schema, "minItems");
        const csilk_json_t* maxi = csilk_json_get(schema, "maxItems");
        if (mini && csilk_json_is_number(mini) && (double)an < csilk_json_number_value(mini)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: array has fewer items than minItems", path);
            }
            return false;
        }
        if (maxi && csilk_json_is_number(maxi) && (double)an > csilk_json_number_value(maxi)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: array has more items than maxItems", path);
            }
            return false;
        }
        const csilk_json_t* item_schema = csilk_json_get_object(schema, "items");
        if (item_schema) {
            for (size_t i = 0; i < an; i++) {
                char child_path[256];
                snprintf(child_path, sizeof(child_path), "%s[%zu]", path, i);
                if (!validate_json_node(csilk_json_array_get(val, i),
                                        item_schema,
                                        child_path,
                                        depth + 1,
                                        err_buf,
                                        err_cap)) {
                    return false;
                }
            }
        }
    }

    if (csilk_json_is_object(val)) {
        const csilk_json_t* req = csilk_json_get_array(schema, "required");
        if (req && csilk_json_is_array(req)) {
            size_t rn = csilk_json_array_size(req);
            for (size_t i = 0; i < rn; i++) {
                const char* rkey = csilk_json_string_value(csilk_json_array_get(req, i));
                if (rkey && rkey[0] && csilk_json_get(val, rkey) == NULL) {
                    if (err_buf && err_cap > 0) {
                        snprintf(err_buf, err_cap, "%s: missing required property '%s'", path, rkey);
                    }
                    return false;
                }
            }
        }
        const csilk_json_t* props = csilk_json_get_object(schema, "properties");
        const csilk_json_t* add_prop = csilk_json_get(schema, "additionalProperties");
        bool                forbid_extra = (add_prop && csilk_json_is_bool(add_prop) &&
                                            !csilk_json_bool_value(add_prop));
        size_t              vn = csilk_json_object_size(val);
        for (size_t i = 0; i < vn; i++) {
            const char*         k = csilk_json_object_key(val, i);
            const csilk_json_t* v = csilk_json_object_val(val, i);
            if (!k) {
                continue;
            }
            const csilk_json_t* sub_schema = props ? csilk_json_get_object(props, k) : NULL;
            if (!sub_schema) {
                if (forbid_extra) {
                    if (err_buf && err_cap > 0) {
                        snprintf(err_buf, err_cap, "%s: unexpected property '%s'", path, k);
                    }
                    return false;
                }
                continue;
            }
            char child_path[256];
            snprintf(child_path, sizeof(child_path), "%s.%s", path, k);
            if (!validate_json_node(v, sub_schema, child_path, depth + 1, err_buf, err_cap)) {
                return false;
            }
        }
    }
    return true;
}

bool
pico_cli_validate_json_schema(const char*         text,
                              const csilk_json_t* schema,
                              char*               err_buf,
                              size_t              err_cap)
{
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!text || !text[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "empty output");
        }
        return false;
    }
    const char* p = text;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    char* trimmed = NULL;
    if (strncmp(p, "```", 3) == 0) {
        const char* nl = strchr(p, '\n');
        if (nl) {
            const char* start = nl + 1;
            const char* end = strstr(start, "```");
            if (end && end > start) {
                size_t len = (size_t)(end - start);
                trimmed = (char*)malloc(len + 1);
                if (trimmed) {
                    memcpy(trimmed, start, len);
                    trimmed[len] = '\0';
                    p = trimmed;
                }
            }
        }
    }
    csilk_json_t* parsed = csilk_json_parse(p);
    free(trimmed);
    if (!parsed) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "output is not valid JSON");
        }
        return false;
    }
    bool ok = validate_json_node(parsed, schema, "$", 0, err_buf, err_cap);
    csilk_json_free(parsed);
    return ok;
}

static int
write_output_file_atomic(const char* path, const char* content)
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

int
pico_cli_run_exec(int argc, char** argv)
{
    bool is_exec_resume = false;
    if (argc > 0 && strcmp(argv[0], "resume") == 0) {
        is_exec_resume = true;
        argc--;
        argv++;
    }

    cli_opts_t opts;
    if (is_exec_resume) {
        memset(&opts, 0, sizeof(opts));
        opts.cwd = ".";
        opts.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
        opts.approval = AI_APPROVAL_ON_REQUEST;
        opts.max_turns = AI_CODING_DEFAULT_MAX_TURNS;
        const char* pos1 = NULL;
        const char* pos2 = NULL;
        for (int i = 0; i < argc; i++) {
            const char* a = argv[i];
            if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
                opts.help = true;
                break;
            } else if (strcmp(a, "--last") == 0 || strcmp(a, "-l") == 0) {
                opts.continue_latest = true;
            } else if ((strcmp(a, "--cwd") == 0 || strcmp(a, "--cd") == 0 || strcmp(a, "-C") == 0) &&
                       i + 1 < argc) {
                opts.cwd = argv[++i];
            } else if (strcmp(a, "--add-dir") == 0 && i + 1 < argc) {
                if (opts.extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS) {
                    opts.extra_writable_dirs[opts.extra_writable_dir_count++] = argv[++i];
                } else {
                    i++;
                }
            } else if ((strcmp(a, "--sandbox") == 0 || strcmp(a, "-s") == 0) && i + 1 < argc) {
                opts.sandbox = ai_sandbox_mode_from_string(argv[++i]);
                opts.has_sandbox = true;
            } else if ((strcmp(a, "--approval") == 0 || strcmp(a, "--ask-for-approval") == 0 ||
                        strcmp(a, "-a") == 0) &&
                       i + 1 < argc) {
                opts.approval = ai_approval_policy_from_string(argv[++i]);
                opts.has_approval = true;
            } else if (strcmp(a, "--full-auto") == 0) {
                opts.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
                opts.approval = AI_APPROVAL_ON_REQUEST;
                opts.has_sandbox = true;
                opts.has_approval = true;
            } else if (strcmp(a, "--auto") == 0 || strcmp(a, "--yolo") == 0) {
                opts.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
                opts.approval = AI_APPROVAL_NEVER;
                opts.has_sandbox = true;
                opts.has_approval = true;
            } else if (strcmp(a, "--dangerously-bypass-approvals-and-sandbox") == 0) {
                opts.sandbox = AI_SANDBOX_DANGER_FULL_ACCESS;
                opts.approval = AI_APPROVAL_NEVER;
                opts.has_sandbox = true;
                opts.has_approval = true;
            } else if ((strcmp(a, "--model") == 0 || strcmp(a, "-m") == 0) && i + 1 < argc) {
                opts.model = argv[++i];
            } else if (strcmp(a, "--provider") == 0 && i + 1 < argc) {
                opts.provider = argv[++i];
            } else if (strcmp(a, "--effort") == 0 && i + 1 < argc) {
                opts.reasoning_effort = argv[++i];
            } else if ((strcmp(a, "--profile") == 0 || strcmp(a, "-p") == 0) && i + 1 < argc) {
                opts.profile = argv[++i];
            } else if (strcmp(a, "-c") == 0 && i + 1 < argc && strchr(argv[i + 1], '=') != NULL) {
                if (opts.config_override_count < 32) {
                    opts.config_overrides[opts.config_override_count++] = argv[++i];
                } else {
                    i++;
                }
            } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
                opts.config_path = argv[++i];
            } else if ((strcmp(a, "--output-last-message") == 0 || strcmp(a, "-o") == 0) &&
                       i + 1 < argc) {
                opts.output_last_message = argv[++i];
            } else if (strcmp(a, "--output-schema") == 0 && i + 1 < argc) {
                opts.output_schema_path = argv[++i];
            } else if (strcmp(a, "--ephemeral") == 0) {
                opts.ephemeral = true;
            } else if (strcmp(a, "--json") == 0) {
                opts.json_output = true;
            } else if (strcmp(a, "--experimental-json") == 0 || strcmp(a, "--codex-events") == 0) {
                opts.json_output = true;
                opts.codex_events = true;
            } else if (strcmp(a, "--thinking") == 0) {
                opts.enable_thinking = true;
                opts.has_thinking = true;
            } else if (strcmp(a, "--search") == 0 || strcmp(a, "--web-search") == 0) {
                opts.enable_web_search = true;
                opts.has_web_search = true;
            } else if (strcmp(a, "-v") == 0 || strcmp(a, "--verbose") == 0) {
                opts.verbose = true;
            } else if (!pos1) {
                pos1 = a;
            } else if (!pos2) {
                pos2 = a;
            } else {
                fprintf(stderr, "Unknown option: %s\n", a);
                print_exec_usage();
                return 1;
            }
        }
        if (opts.continue_latest) {
            opts.prompt = pos1;
        } else if (pos1 && pos2) {
            opts.resume_id = pos1;
            opts.prompt = pos2;
        } else if (pos1) {
            opts.continue_latest = true;
            opts.prompt = pos1;
        }
    } else if (parse_cli_opts(argc, argv, &opts, true) != 0) {
        print_exec_usage();
        return 1;
    }

    if (opts.help) {
        print_exec_usage();
        return 0;
    }

    char*       stdin_prompt = NULL;
    const char* prompt = opts.prompt;
    if (!prompt || strcmp(prompt, "-") == 0) {
        if (!isatty(STDIN_FILENO) || (prompt && strcmp(prompt, "-") == 0)) {
            stdin_prompt = read_stdin_all();
            prompt = stdin_prompt;
        }
    }
    if (!prompt || !prompt[0]) {
        fprintf(stderr, "Error: prompt is required for `pico-agent exec`\n");
        free(stdin_prompt);
        print_exec_usage();
        return 1;
    }

    char ws_real[PATH_MAX];
    if (!realpath(opts.cwd, ws_real)) {
        fprintf(stderr, "Error: workspace directory does not exist: %s\n", opts.cwd);
        free(stdin_prompt);
        return 1;
    }

    char*         schema_wrapped_prompt = NULL;
    csilk_json_t* parsed_output_schema = NULL;
    if (opts.output_schema_path && opts.output_schema_path[0]) {
        char* schema_text = read_file_text_simple(opts.output_schema_path);
        if (!schema_text) {
            fprintf(stderr, "Error: cannot read --output-schema file: %s\n", opts.output_schema_path);
            free(stdin_prompt);
            return 1;
        }
        parsed_output_schema = csilk_json_parse(schema_text);
        if (!parsed_output_schema) {
            fprintf(stderr, "Error: invalid JSON in --output-schema file: %s\n", opts.output_schema_path);
            free(schema_text);
            free(stdin_prompt);
            return 1;
        }
        size_t slen = strlen(prompt) + strlen(schema_text) + 256;
        schema_wrapped_prompt = (char*)malloc(slen);
        if (schema_wrapped_prompt) {
            snprintf(schema_wrapped_prompt,
                     slen,
                     "%s\n\n[OUTPUT SCHEMA REQUIREMENT]\n"
                     "Respond with ONLY valid JSON matching the following JSON Schema (no extra prose):\n%s\n",
                     prompt,
                     schema_text);
            prompt = schema_wrapped_prompt;
        }
        free(schema_text);
    }

    char err_buf[256] = {0};
    if (pico_local_runtime_init(opts.config_path, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: %s\n", err_buf[0] ? err_buf : "local runtime init failed");
        csilk_json_free(parsed_output_schema);
        free(schema_wrapped_prompt);
        free(stdin_prompt);
        return 1;
    }

    pico_coding_config_t cfg;
    apply_layered_config(ws_real, &opts, &cfg);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = cli_sigint_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);

    ai_approval_session_cache_t cache;
    ai_approval_session_cache_init(&cache);
    csilk_json_t* history = csilk_json_array();
    char          session_id[64] = {0};
    pico_cli_session_generate_id(session_id, sizeof(session_id));
    int    total_tokens = 0;
    double total_cost = 0.0;

    if (opts.resume_id || opts.continue_latest) {
        char target_id[64] = {0};
        if (opts.resume_id) {
            snprintf(target_id, sizeof(target_id), "%s", opts.resume_id);
        } else if (pico_cli_session_find_latest(ws_real, target_id, sizeof(target_id)) != 0) {
            target_id[0] = '\0';
        }
        if (target_id[0]) {
            pico_cli_session_meta_t loaded;
            csilk_json_t*           lhist = NULL;
            if (pico_cli_session_load(target_id, &loaded, &lhist) == 0 && lhist) {
                csilk_json_free(history);
                history = lhist;
                snprintf(session_id, sizeof(session_id), "%s", loaded.id);
                total_tokens = loaded.total_tokens;
                total_cost = loaded.total_cost;
            } else {
                fprintf(stderr, "Error: session not found: %s\n", target_id);
                csilk_json_free(history);
                ai_approval_session_cache_free(&cache);
                pico_local_runtime_shutdown();
                csilk_json_free(parsed_output_schema);
                free(schema_wrapped_prompt);
                free(stdin_prompt);
                return 1;
            }
        } else if (is_exec_resume) {
            fprintf(stderr, "Error: no previous session found for workspace %s\n", ws_real);
            csilk_json_free(history);
            ai_approval_session_cache_free(&cache);
            pico_local_runtime_shutdown();
            csilk_json_free(parsed_output_schema);
            free(schema_wrapped_prompt);
            free(stdin_prompt);
            return 1;
        }
    }

    g_cli_codex_events = opts.codex_events;
    g_cli_verbose = opts.verbose;
    snprintf(g_cli_thread_id, sizeof(g_cli_thread_id), "%s", session_id);

    bool               has_tty = (access("/dev/tty", R_OK | W_OK) == 0);
    ai_runtime_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    char* session_hook_ctx = NULL;
    char* prompt_hook_ctx = NULL;
    char* effective_prompt = NULL;
    const char* turn_prompt = prompt;
    coding_hooks_run_session_start(
        ws_real, session_id, is_exec_resume ? "resume" : "exec", &session_hook_ctx);
    {
        char ups_block[512] = {0};
        if (!coding_hooks_run_user_prompt_submit(
                ws_real, session_id, prompt, &prompt_hook_ctx, ups_block, sizeof(ups_block))) {
            fprintf(stderr,
                    "Error: prompt blocked by UserPromptSubmit hook: %s\n",
                    ups_block[0] ? ups_block : "blocked");
            free(session_hook_ctx);
            free(prompt_hook_ctx);
            csilk_json_free(history);
            ai_approval_session_cache_free(&cache);
            pico_local_runtime_shutdown();
            csilk_json_free(parsed_output_schema);
            free(schema_wrapped_prompt);
            free(stdin_prompt);
            return 2;
        }
    }
    if ((session_hook_ctx && session_hook_ctx[0]) || (prompt_hook_ctx && prompt_hook_ctx[0])) {
        size_t need = strlen(prompt) +
                      (session_hook_ctx ? strlen(session_hook_ctx) + 32 : 0) +
                      (prompt_hook_ctx ? strlen(prompt_hook_ctx) + 32 : 0) + 16;
        effective_prompt = (char*)malloc(need);
        if (effective_prompt) {
            snprintf(effective_prompt, need, "%s", prompt);
            if (session_hook_ctx && session_hook_ctx[0]) {
                strcat(effective_prompt, "\n\n[SESSION HOOK CONTEXT]\n");
                strcat(effective_prompt, session_hook_ctx);
            }
            if (prompt_hook_ctx && prompt_hook_ctx[0]) {
                strcat(effective_prompt, "\n\n[PROMPT HOOK CONTEXT]\n");
                strcat(effective_prompt, prompt_hook_ctx);
            }
            turn_prompt = effective_prompt;
        }
    }
    free(session_hook_ctx);
    free(prompt_hook_ctx);
    char* last_msg = NULL;
    int   rc = run_single_turn(ws_real,
                               opts.extra_writable_dirs,
                               opts.extra_writable_dir_count,
                               opts.sandbox,
                               opts.approval,
                               opts.provider,
                               opts.model,
                               opts.reasoning_effort,
                               opts.max_turns,
                               opts.enable_thinking,
                               opts.enable_web_search,
                               opts.image_paths,
                               opts.image_count,
                               opts.json_output,
                               &cache,
                               NULL,
                               &history,
                               turn_prompt,
                               has_tty && !opts.json_output,
                               &stats,
                               &last_msg);
    free(effective_prompt);

    coding_hooks_run_stop(ws_real,
                          session_id,
                          rc == 0 ? "ok" : "error",
                          stats.total_tokens,
                          last_msg ? last_msg : "");
    if (cfg.notify_cmd[0]) {
        pico_cli_fire_notify(cfg.notify_cmd,
                             session_id,
                             ws_real,
                             rc == 0 ? "ok" : "error",
                             stats.total_tokens,
                             last_msg ? last_msg : "",
                             true);
    }

    bool is_git_repo = false;
    {
        char gdir[PATH_MAX];
        snprintf(gdir, sizeof(gdir), "%s", ws_real);
        for (int depth = 0; depth < 32; depth++) {
            char gp[PATH_MAX + 16];
            if (snprintf(gp, sizeof(gp), "%s/.git", gdir) < (int)sizeof(gp) &&
                access(gp, F_OK) == 0) {
                is_git_repo = true;
                break;
            }
            char* sl = strrchr(gdir, '/');
            if (!sl || sl == gdir) {
                break;
            }
            *sl = '\0';
        }
    }
    (void)opts.color_mode;
    if (!is_git_repo && !opts.skip_git_repo_check && !opts.json_output) {
        fprintf(stderr, "[note] workspace is not a git repository (use --skip-git-repo-check to silence)\n");
        fflush(stderr);
    }

    if (opts.output_last_message && opts.output_last_message[0] && last_msg) {
        if (write_output_file_atomic(opts.output_last_message, last_msg) != 0) {
            fprintf(stderr, "Error: failed to write --output-last-message: %s\n", opts.output_last_message);
            rc = 1;
        }
    }
    if (rc == 0 && parsed_output_schema) {
        char verr[256] = {0};
        if (!pico_cli_validate_json_schema(last_msg, parsed_output_schema, verr, sizeof(verr))) {
            /* Automatic single repair turn matching Codex --output-schema UX */
            char repair_prompt[1024];
            snprintf(repair_prompt,
                     sizeof(repair_prompt),
                     "Your previous response failed JSON Schema validation: %s\n"
                     "Respond again with ONLY valid JSON matching the required schema (no extra prose).",
                     verr[0] ? verr : "schema mismatch");
            char*              repaired = NULL;
            ai_runtime_stats_t rstats;
            memset(&rstats, 0, sizeof(rstats));
            int rrc = run_single_turn(ws_real,
                                      opts.extra_writable_dirs,
                                      opts.extra_writable_dir_count,
                                      opts.sandbox,
                                      opts.approval,
                                      opts.provider,
                                      opts.model,
                                      opts.reasoning_effort,
                                      opts.max_turns,
                                      opts.enable_thinking,
                                      opts.enable_web_search,
                                      NULL,
                                      0,
                                      opts.json_output,
                                      &cache,
                                      NULL,
                                      &history,
                                      repair_prompt,
                                      false,
                                      &rstats,
                                      &repaired);
            stats.total_tokens += rstats.total_tokens;
            stats.prompt_tokens += rstats.prompt_tokens;
            stats.completion_tokens += rstats.completion_tokens;
            stats.total_cost += rstats.total_cost;
            if (rrc == 0 && repaired && repaired[0]) {
                free(last_msg);
                last_msg = repaired;
                repaired = NULL;
                if (opts.output_last_message && opts.output_last_message[0]) {
                    (void)write_output_file_atomic(opts.output_last_message, last_msg);
                }
            }
            free(repaired);
            verr[0] = '\0';
            if (rrc != 0 ||
                !pico_cli_validate_json_schema(last_msg, parsed_output_schema, verr, sizeof(verr))) {
                fprintf(stderr,
                        "Error: final output failed --output-schema validation: %s\n",
                        verr[0] ? verr : "schema mismatch");
                rc = 1;
            }
        }
    }

    if (!opts.ephemeral && csilk_json_array_size(history) > 0) {
        total_tokens += stats.total_tokens;
        total_cost += stats.total_cost;
        plain_save_session(session_id,
                           ws_real,
                           opts.provider,
                           opts.model,
                           opts.sandbox,
                           opts.approval,
                           total_tokens,
                           total_cost,
                           history);
    }

    g_cli_codex_events = false;
    g_cli_verbose = false;
    g_cli_thread_id[0] = '\0';
    csilk_json_free(parsed_output_schema);
    free(last_msg);
    csilk_json_free(history);
    ai_approval_session_cache_free(&cache);
    pico_local_runtime_shutdown();
    free(schema_wrapped_prompt);
    free(stdin_prompt);
    return rc;
}

static int
run_interactive_with_opts(cli_opts_t* opts)
{
    char ws_real[PATH_MAX];
    if (!realpath(opts->cwd, ws_real)) {
        fprintf(stderr, "Error: workspace directory does not exist: %s\n", opts->cwd);
        return 1;
    }

    char err_buf[256] = {0};
    if (pico_local_runtime_init(opts->config_path, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: %s\n", err_buf[0] ? err_buf : "local runtime init failed");
        return 1;
    }

    pico_coding_config_t cfg;
    apply_layered_config(ws_real, opts, &cfg);

    if (!opts->plain && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO)) {
        pico_tui_options_t tui_opts = {
            .workspace_root = ws_real,
            .sandbox = opts->sandbox,
            .approval = opts->approval,
            .provider = opts->provider,
            .model = opts->model,
            .reasoning_effort = opts->reasoning_effort,
            .max_turns = opts->max_turns,
            .enable_thinking = opts->enable_thinking,
            .enable_web_search = opts->enable_web_search,
            .auto_compact_pct = cfg.auto_compact_pct,
            .enable_bell = cfg.has_bell ? cfg.bell : false,
            .enable_mouse_scroll = cfg.tui_mouse_scroll,
            .history_disabled = cfg.history_disabled,
            .notify_cmd = cfg.notify_cmd,
            .image_count = opts->image_count,
            .resume_session_id = opts->resume_id,
            .continue_latest = opts->continue_latest,
            .open_resume_picker = opts->open_resume_picker,
            .fork_session = opts->fork_session,
            .ephemeral = opts->ephemeral,
            .context_window = cfg.context_window,
            .initial_prompt = opts->prompt,
        };
        for (size_t ei = 0;
             ei < opts->extra_writable_dir_count && ei < AI_MAX_EXTRA_WRITABLE_DIRS;
             ei++) {
            tui_opts.extra_writable_dirs[ei] = opts->extra_writable_dirs[ei];
        }
        tui_opts.extra_writable_dir_count = opts->extra_writable_dir_count;
        for (size_t ii = 0; ii < opts->image_count && ii < AI_VISION_MAX_IMAGES; ii++) {
            tui_opts.image_paths[ii] = opts->image_paths[ii];
        }
        int trc = pico_tui_run(&tui_opts);
        pico_local_runtime_shutdown();
        return trc;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = cli_sigint_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);

    ai_approval_session_cache_t cache;
    ai_approval_session_cache_init(&cache);
    pico_undo_stack_t undo_stack;
    pico_undo_stack_init(&undo_stack);
    csilk_json_t* history = csilk_json_array();
    char          session_id[64] = {0};
    pico_cli_session_generate_id(session_id, sizeof(session_id));

    char                 cur_model[128] = {0};
    char                 cur_provider[64] = {0};
    char                 cur_effort[16] = {0};
    ai_sandbox_mode_t    cur_sandbox = opts->sandbox;
    ai_approval_policy_t cur_approval = opts->approval;
    bool                 cur_thinking = opts->enable_thinking;
    int                  total_tokens = 0;
    int                  last_prompt_tokens = 0;
    int                  total_tool_calls = 0;
    double               total_cost = 0.0;

    if (opts->model) {
        snprintf(cur_model, sizeof(cur_model), "%s", opts->model);
    }
    if (opts->provider) {
        snprintf(cur_provider, sizeof(cur_provider), "%s", opts->provider);
    }
    if (opts->reasoning_effort && strcmp(opts->reasoning_effort, "auto") != 0) {
        snprintf(cur_effort, sizeof(cur_effort), "%s", opts->reasoning_effort);
    }

    if (opts->resume_id || opts->continue_latest) {
        char target_id[64] = {0};
        if (opts->resume_id) {
            snprintf(target_id, sizeof(target_id), "%s", opts->resume_id);
        } else if (pico_cli_session_find_latest(ws_real, target_id, sizeof(target_id)) != 0) {
            target_id[0] = '\0';
        }
        if (target_id[0]) {
            pico_cli_session_meta_t loaded;
            csilk_json_t*           lhist = NULL;
            if (pico_cli_session_load(target_id, &loaded, &lhist) == 0 && lhist) {
                csilk_json_free(history);
                history = lhist;
                if (opts->fork_session) {
                    pico_cli_session_generate_id(session_id, sizeof(session_id));
                } else {
                    snprintf(session_id, sizeof(session_id), "%s", loaded.id);
                }
                if (!opts->model && loaded.model[0]) {
                    snprintf(cur_model, sizeof(cur_model), "%s", loaded.model);
                }
                if (!opts->provider && loaded.provider[0]) {
                    snprintf(cur_provider, sizeof(cur_provider), "%s", loaded.provider);
                }
                total_tokens = loaded.total_tokens;
                last_prompt_tokens = loaded.last_prompt_tokens;
                total_cost = loaded.total_cost;
            }
        }
    }

    char branch[128] = {0};
    int  dirty = 0;
    pico_cli_git_summary(ws_real, branch, sizeof(branch), &dirty);

    printf("pico-agent cli\n");
    printf("  workspace: %s%s%s%s\n",
           ws_real,
           branch[0] ? " (git: " : "",
           branch[0] ? branch : "",
           branch[0] ? ")" : "");
    if (dirty > 0) {
        printf("  dirty:     %d file(s)\n", dirty);
    }
    printf("  session:   %s%s\n", session_id, opts->ephemeral ? " (ephemeral)" : "");
    printf("  sandbox:   %s (%s)\n",
           ai_sandbox_mode_to_string(cur_sandbox),
           coding_bwrap_available() ? "bwrap" : "direct");
    printf("  approval:  %s\n", ai_approval_policy_to_string(cur_approval));
    printf("  commands:  /help /mode /cwd /sandbox /approval /model /effort /diff /undo /compact /status /sessions /resume /fork /skills /mcp /retry /export /init /clear /exit\n\n");

    char warn_buf[256] = {0};
    if (!pico_cli_check_provider_ready(
            cur_provider, NULL, 0, NULL, 0, warn_buf, sizeof(warn_buf)) &&
        warn_buf[0]) {
        fprintf(stderr, "WARN: %s\n", warn_buf);
    }

    if (opts->prompt && opts->prompt[0]) {
        g_cli_verbose = opts->verbose;
        ai_runtime_stats_t st;
        memset(&st, 0, sizeof(st));
        run_single_turn(ws_real,
                        opts->extra_writable_dirs,
                        opts->extra_writable_dir_count,
                        cur_sandbox,
                        cur_approval,
                        cur_provider,
                        cur_model,
                        cur_effort,
                        opts->max_turns,
                        cur_thinking,
                        opts->enable_web_search,
                        opts->image_paths,
                        opts->image_count,
                        false,
                        &cache,
                        &undo_stack,
                        &history,
                        opts->prompt,
                        true,
                        &st,
                        NULL);
        total_tokens += st.total_tokens;
        total_tool_calls += st.tool_calls_count;
        total_cost += st.total_cost;
        if (!opts->ephemeral) {
            plain_save_session(session_id,
                               ws_real,
                               cur_provider,
                               cur_model,
                               cur_sandbox,
                               cur_approval,
                               total_tokens,
                               total_cost,
                               history);
        }
    }

    char*  line = NULL;
    char*  last_failed_prompt = NULL;
    size_t cap = 0;
    for (;;) {
        g_cli_cancel = false;
        printf("pico> ");
        fflush(stdout);
        ssize_t n = getline(&line, &cap, stdin);
        if (n < 0) {
            if (g_cli_cancel && !feof(stdin)) {
                printf("\n(Use /exit or Ctrl-D to quit)\n");
                clearerr(stdin);
                continue;
            }
            printf("\n");
            break;
        }
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0) {
            continue;
        }

        if (strcmp(line, "/exit") == 0 || strcmp(line, "/quit") == 0) {
            break;
        } else if (strcmp(line, "/help") == 0) {
            print_cli_usage();
        } else if (line[0] == '!') {
            const char* cmd = line + 1;
            while (*cmd == ' ') {
                cmd++;
            }
            if (cmd[0]) {
                coding_shell_result_t sres;
                coding_shell_run(ws_real,
                                 NULL,
                                 cmd,
                                 AI_SANDBOX_DANGER_FULL_ACCESS,
                                 true,
                                 60000,
                                 &g_cli_cancel,
                                 shell_print_chunk,
                                 NULL,
                                 &sres);
                printf("[exit %d%s%s]\n",
                       sres.exit_code,
                       sres.timed_out ? " timed out" : "",
                       sres.cancelled ? " cancelled" : "");
                coding_shell_result_free(&sres);
            }
        } else if (strcmp(line, "/clear") == 0) {
            csilk_json_free(history);
            history = csilk_json_array();
            last_prompt_tokens = 0;
            ai_approval_session_cache_clear(&cache);
            pico_undo_stack_clear(&undo_stack);
            pico_cli_session_generate_id(session_id, sizeof(session_id));
            free(last_failed_prompt);
            last_failed_prompt = NULL;
            total_tokens = 0;
            total_tool_calls = 0;
            total_cost = 0.0;
            printf("Conversation and session approvals cleared (new session: %s).\n", session_id);
        } else if (strcmp(line, "/mode") == 0) {
            printf("sandbox=%s approval=%s\n",
                   ai_sandbox_mode_to_string(cur_sandbox),
                   ai_approval_policy_to_string(cur_approval));
        } else if (strncmp(line, "/mode ", 6) == 0) {
            const char* m = line + 6;
            if (strcmp(m, "plan") == 0) {
                cur_sandbox = AI_SANDBOX_READ_ONLY;
                cur_approval = AI_APPROVAL_ON_REQUEST;
                printf("Mode: plan (read-only + on-request)\n");
            } else if (strcmp(m, "edit") == 0) {
                cur_sandbox = AI_SANDBOX_WORKSPACE_WRITE;
                cur_approval = AI_APPROVAL_ON_REQUEST;
                printf("Mode: edit (workspace-write + on-request)\n");
            } else if (strcmp(m, "auto") == 0 || strcmp(m, "yolo") == 0) {
                cur_sandbox = AI_SANDBOX_WORKSPACE_WRITE;
                cur_approval = AI_APPROVAL_NEVER;
                printf("Mode: auto (workspace-write + never)\n");
            } else {
                printf("Unknown mode: %s (expected plan | edit | auto)\n", m);
            }
        } else if (strncmp(line, "/cwd ", 5) == 0) {
            char next_real[PATH_MAX];
            if (realpath(line + 5, next_real)) {
                snprintf(ws_real, sizeof(ws_real), "%s", next_real);
                printf("Workspace changed to: %s\n", ws_real);
            } else {
                printf("Invalid directory: %s\n", line + 5);
            }
        } else if (strncmp(line, "/sandbox ", 9) == 0) {
            cur_sandbox = ai_sandbox_mode_from_string(line + 9);
            printf("Sandbox mode: %s\n", ai_sandbox_mode_to_string(cur_sandbox));
        } else if (strncmp(line, "/approval ", 10) == 0) {
            cur_approval = ai_approval_policy_from_string(line + 10);
            printf("Approval policy: %s\n", ai_approval_policy_to_string(cur_approval));
        } else if (strcmp(line, "/model") == 0) {
            char list_buf[2048];
            pico_cli_format_models_list(cur_provider, cur_model, list_buf, sizeof(list_buf));
            printf("%s\n", list_buf);
        } else if (strncmp(line, "/model ", 7) == 0) {
            const char* arg = line + 7;
            const char* slash = strchr(arg, '/');
            if (slash && slash > arg && slash[1]) {
                size_t plen = (size_t)(slash - arg);
                if (plen >= sizeof(cur_provider)) {
                    plen = sizeof(cur_provider) - 1;
                }
                memcpy(cur_provider, arg, plen);
                cur_provider[plen] = '\0';
                snprintf(cur_model, sizeof(cur_model), "%s", slash + 1);
                printf("Provider/model set to: %s/%s\n", cur_provider, cur_model);
            } else {
                snprintf(cur_model, sizeof(cur_model), "%s", arg);
                printf("Model set to: %s\n", cur_model);
            }
        } else if (strcmp(line, "/provider") == 0) {
            char list_buf[2048];
            pico_cli_format_models_list(cur_provider, cur_model, list_buf, sizeof(list_buf));
            printf("%s\n", list_buf);
        } else if (strncmp(line, "/provider ", 10) == 0) {
            snprintf(cur_provider, sizeof(cur_provider), "%s", line + 10);
            printf("Provider set to: %s\n", cur_provider);
        } else if (strcmp(line, "/effort") == 0) {
            printf("Reasoning effort: %s\n", cur_effort[0] ? cur_effort : "auto");
        } else if (strncmp(line, "/effort ", 8) == 0) {
            const char* ef = line + 8;
            if (strcmp(ef, "auto") == 0) {
                cur_effort[0] = '\0';
                printf("Reasoning effort: auto\n");
            } else if (strcmp(ef, "low") == 0 || strcmp(ef, "medium") == 0 ||
                       strcmp(ef, "high") == 0) {
                snprintf(cur_effort, sizeof(cur_effort), "%s", ef);
                printf("Reasoning effort: %s\n", cur_effort);
            } else {
                printf("Invalid effort: %s (expected auto | low | medium | high)\n", ef);
            }
        } else if (strcmp(line, "/thinking") == 0) {
            cur_thinking = !cur_thinking;
            printf("Thinking mode: %s\n", cur_thinking ? "ON" : "OFF");
        } else if (strcmp(line, "/diff") == 0 || strncmp(line, "/diff ", 6) == 0) {
            if (strncmp(line, "/diff ", 6) == 0 && line[6]) {
                char escaped[PATH_MAX * 2];
                char cmd[PATH_MAX * 2 + 64];
                if (shell_escape_single_quoted(line + 6, escaped, sizeof(escaped))) {
                    snprintf(cmd, sizeof(cmd), "git diff HEAD -- %s", escaped);
                    coding_shell_result_t sres;
                    coding_shell_run(ws_real,
                                     NULL,
                                     cmd,
                                     AI_SANDBOX_READ_ONLY,
                                     false,
                                     4000,
                                     NULL,
                                     shell_print_chunk,
                                     NULL,
                                     &sres);
                    coding_shell_result_free(&sres);
                } else {
                    printf("Path too long for /diff.\n");
                }
            } else {
                char* br = NULL;
                char* st = NULL;
                char* df = NULL;
                coding_get_git_diff(ws_real, &br, &st, &df);
                printf("Branch: %s\n%s\n%s\n", br ? br : "", st ? st : "", df ? df : "");
                free(br);
                free(st);
                free(df);
            }
        } else if (strcmp(line, "/undo") == 0) {
            char   summary[512] = {0};
            size_t hlen = csilk_json_array_size(history);
            int    cnt = pico_undo_pop_and_restore(&undo_stack, summary, sizeof(summary), &hlen);
            if (cnt > 0) {
                truncate_history_to(&history, hlen);
                plain_save_session(session_id,
                                   ws_real,
                                   cur_provider,
                                   cur_model,
                                   cur_sandbox,
                                   cur_approval,
                                   total_tokens,
                                   total_cost,
                                   history);
                printf("Undid %d file(s): %s\n", cnt, summary);
            } else {
                printf("Nothing to undo.\n");
            }
        } else if (strcmp(line, "/compact") == 0 || strncmp(line, "/compact ", 9) == 0) {
            char touched[2048] = {0};
            pico_undo_format_touched_files(&undo_stack, touched, sizeof(touched));
            coding_compact_options_t copts;
            coding_compact_options_init(&copts);
            copts.trigger = CODING_COMPACT_TRIGGER_MANUAL;
            copts.focus = (strncmp(line, "/compact ", 9) == 0 && line[9]) ? line + 9 : NULL;
            copts.provider = cur_provider;
            copts.model = cur_model;
            copts.workspace_root = ws_real;
            copts.session_id = session_id;
            copts.modified_files_summary = touched;
            copts.context_window = cfg.context_window;
            copts.keep_min_messages = 4;
            copts.allow_llm = true;
            copts.run_hooks = true;

            coding_compact_result_t cres;
            if (coding_compact_history(&history, &copts, &cres) == 0 && cres.compacted) {
                last_prompt_tokens = 0;
                if (!opts->ephemeral) {
                    plain_save_session(session_id,
                                       ws_real,
                                       cur_provider,
                                       cur_model,
                                       cur_sandbox,
                                       cur_approval,
                                       total_tokens,
                                       total_cost,
                                       history);
                }
                printf("Compacted %zu message(s) (%s) (~%zu -> ~%zu est. tokens).\n",
                       cres.messages_compacted,
                       cres.strategy_name,
                       cres.tokens_before,
                       cres.tokens_after);
            } else if (cres.blocked_by_hook) {
                printf("Compaction blocked by PreCompact hook: %s\n", cres.block_reason);
            } else {
                printf("Nothing to compact yet (%zu messages, ~%zu est. tokens).\n",
                       cres.messages_before,
                       coding_compact_effective_context_tokens(cres.tokens_before, last_prompt_tokens));
            }
            coding_compact_result_free(&cres);
        } else if (strcmp(line, "/fork") == 0) {
            pico_cli_session_generate_id(session_id, sizeof(session_id));
            if (!opts->ephemeral) {
                plain_save_session(session_id,
                                   ws_real,
                                   cur_provider,
                                   cur_model,
                                   cur_sandbox,
                                   cur_approval,
                                   total_tokens,
                                   total_cost,
                                   history);
            }
            printf("Forked current session into %s\n", session_id);
        } else if (strcmp(line, "/skills") == 0) {
            coding_skill_meta_t sk[32];
            size_t              cnt = coding_skills_discover(ws_real, sk, 32);
            if (cnt == 0) {
                printf("No local SKILL.md entries found.\n");
            } else {
                for (size_t i = 0; i < cnt; i++) {
                    printf("  - %s [%s]: %s\n",
                           sk[i].name,
                           sk[i].source,
                           sk[i].description[0] ? sk[i].description : "(no description)");
                }
            }
        } else if (strcmp(line, "/mcp") == 0) {
            coding_local_mcp_server_info_t srvs[32];
            size_t                         cnt = coding_local_mcp_list_servers(ws_real, srvs, 32);
            if (cnt == 0) {
                printf("No local MCP servers configured.\n");
            } else {
                for (size_t i = 0; i < cnt; i++) {
                    printf("  - %s [%s%s]: %s\n",
                           srvs[i].name,
                           srvs[i].transport,
                           srvs[i].enabled ? "" : ", disabled",
                           srvs[i].target);
                }
            }
        } else if (strcmp(line, "/status") == 0 || strcmp(line, "/stats") == 0 ||
                   strcmp(line, "/cost") == 0) {
            printf("Session:  %s\n"
                   "Messages: %zu (~%zu est. tokens)\n"
                   "Usage:    %d tokens, %d tool calls, $%.4f\n"
                   "Mode:     %s / %s\n"
                   "Model:    %s%s%s\n",
                   session_id,
                   csilk_json_array_size(history),
                   pico_cli_estimate_history_tokens(history),
                   total_tokens,
                   total_tool_calls,
                   total_cost,
                   ai_sandbox_mode_to_string(cur_sandbox),
                   ai_approval_policy_to_string(cur_approval),
                   cur_provider[0] ? cur_provider : "default",
                   cur_model[0] ? "/" : "",
                   cur_model[0] ? cur_model : "");
        } else if (strcmp(line, "/sessions") == 0 || strcmp(line, "/sessions all") == 0) {
            bool all = (strcmp(line, "/sessions all") == 0);
            pico_cli_session_meta_t items[12];
            int cnt = pico_cli_session_list(all ? NULL : ws_real, items, 12);
            if (cnt == 0) {
                printf("No saved sessions found.\n");
            } else {
                for (int i = 0; i < cnt; i++) {
                    printf("  [%d] %s  (%d msgs, %d tok)  %s\n",
                           i + 1,
                           items[i].id,
                           items[i].message_count,
                           items[i].total_tokens,
                           items[i].title[0] ? items[i].title : "(untitled)");
                }
            }
        } else if (strncmp(line, "/resume ", 8) == 0) {
            const char* arg = line + 8;
            char        target[64] = {0};
            int         idx = atoi(arg);
            if (idx > 0 && idx <= 12) {
                pico_cli_session_meta_t items[12];
                int cnt = pico_cli_session_list(ws_real, items, 12);
                if (idx <= cnt) {
                    snprintf(target, sizeof(target), "%s", items[idx - 1].id);
                }
            }
            if (!target[0]) {
                snprintf(target, sizeof(target), "%s", arg);
            }
            pico_cli_session_meta_t loaded;
            csilk_json_t*           lhist = NULL;
            if (pico_cli_session_load(target, &loaded, &lhist) == 0 && lhist) {
                csilk_json_free(history);
                history = lhist;
                snprintf(session_id, sizeof(session_id), "%s", loaded.id);
                total_tokens = loaded.total_tokens;
                total_cost = loaded.total_cost;
                pico_undo_stack_clear(&undo_stack);
                printf("Resumed session %s (%zu messages).\n",
                       session_id,
                       csilk_json_array_size(history));
            } else {
                printf("Session not found: %s\n", arg);
            }
        } else if (strcmp(line, "/export") == 0 || strncmp(line, "/export ", 8) == 0) {
            char out_path[PATH_MAX + 128];
            if (strncmp(line, "/export ", 8) == 0 && line[8]) {
                snprintf(out_path, sizeof(out_path), "%s", line + 8);
            } else {
                snprintf(out_path, sizeof(out_path), "%s/pico-session-%s.md", ws_real, session_id);
            }
            if (pico_cli_export_markdown(out_path, ws_real, cur_model, history) == 0) {
                printf("Exported session to %s\n", out_path);
            } else {
                printf("Failed to export session to %s\n", out_path);
            }
        } else if (strcmp(line, "/init") == 0) {
            char agents_path[PATH_MAX + 32];
            snprintf(agents_path, sizeof(agents_path), "%s/AGENTS.md", ws_real);
            if (access(agents_path, F_OK) == 0) {
                printf("AGENTS.md already exists at %s\n", agents_path);
            } else {
                FILE* fp = fopen(agents_path, "wb");
                if (fp) {
                    fprintf(fp,
                            "# AGENTS.md\n\n"
                            "## Build & Test\n"
                            "- Describe build and verification commands here.\n\n"
                            "## Conventions\n"
                            "- Keep edits minimal, idiomatic, and verified.\n");
                    fclose(fp);
                    printf("Created %s\n", agents_path);
                } else {
                    printf("Failed to create %s\n", agents_path);
                }
            }
        } else {
            bool is_retry_cmd = (strcmp(line, "/retry") == 0);
            const char* prompt_to_run = line;
            if (is_retry_cmd) {
                if (!last_failed_prompt || !last_failed_prompt[0]) {
                    printf("No failed turn to retry.\n");
                    continue;
                }
                prompt_to_run = last_failed_prompt;
            }
            int ac_pct = coding_compact_resolve_threshold_pct(cfg.auto_compact_pct);
            if (ac_pct > 0 && history && csilk_json_array_size(history) > 4) {
                int    eff_cw = coding_compact_resolve_context_window(cfg.context_window);
                size_t est_tok = coding_compact_estimate_history_tokens(history);
                size_t eff_tok = coding_compact_effective_context_tokens(est_tok, last_prompt_tokens);
                if ((int)((eff_tok * 100) / (size_t)eff_cw) >= ac_pct) {
                    char touched[2048] = {0};
                    pico_undo_format_touched_files(&undo_stack, touched, sizeof(touched));
                    coding_compact_options_t copts;
                    coding_compact_options_init(&copts);
                    copts.trigger = CODING_COMPACT_TRIGGER_AUTO;
                    copts.provider = cur_provider;
                    copts.model = cur_model;
                    copts.workspace_root = ws_real;
                    copts.session_id = session_id;
                    copts.modified_files_summary = touched;
                    copts.context_window = cfg.context_window;
                    copts.auto_compact_pct = ac_pct;
                    copts.keep_min_messages = 4;
                    copts.allow_llm = true;
                    copts.run_hooks = true;
                    coding_compact_result_t cres;
                    if (coding_compact_history(&history, &copts, &cres) == 0 && cres.compacted) {
                        last_prompt_tokens = 0;
                        printf("[auto-compact] %zu message(s) compacted (%s) (~%zu -> ~%zu est. tokens).\n",
                               cres.messages_compacted,
                               cres.strategy_name,
                               cres.tokens_before,
                               cres.tokens_after);
                    } else if (cres.blocked_by_hook) {
                        printf("[auto-compact] blocked by PreCompact hook: %s\n", cres.block_reason);
                    }
                    coding_compact_result_free(&cres);
                }
            }
            ai_runtime_stats_t st;
            memset(&st, 0, sizeof(st));
            g_cli_verbose = opts->verbose;
            snprintf(g_cli_thread_id, sizeof(g_cli_thread_id), "%s", session_id);
            int trc = run_single_turn(ws_real,
                                      opts->extra_writable_dirs,
                                      opts->extra_writable_dir_count,
                                      cur_sandbox,
                                      cur_approval,
                                      cur_provider,
                                      cur_model,
                                      cur_effort,
                                      opts->max_turns,
                                      cur_thinking,
                                      opts->enable_web_search,
                                      NULL,
                                      0,
                                      false,
                                      &cache,
                                      &undo_stack,
                                      &history,
                                      prompt_to_run,
                                      true,
                                      &st,
                                      NULL);
            if (trc == 0) {
                free(last_failed_prompt);
                last_failed_prompt = NULL;
            } else {
                if (!is_retry_cmd) {
                    free(last_failed_prompt);
                    last_failed_prompt = strdup(prompt_to_run);
                }
                printf("Tip: run /retry to retry the failed request.\n");
            }
            total_tokens += st.total_tokens;
            if (st.last_prompt_tokens > 0) {
                last_prompt_tokens = st.last_prompt_tokens;
            }
            total_tool_calls += st.tool_calls_count;
            total_cost += st.total_cost;
            coding_hooks_run_stop(ws_real, session_id, trc == 0 ? "ok" : "error", st.total_tokens, "");
            if (cfg.notify_cmd[0]) {
                pico_cli_fire_notify(cfg.notify_cmd, session_id, ws_real, trc == 0 ? "ok" : "error", st.total_tokens, "", false);
            }
            if (!opts->ephemeral) {
                plain_save_session(session_id,
                                   ws_real,
                                   cur_provider,
                                   cur_model,
                                   cur_sandbox,
                                   cur_approval,
                                   total_tokens,
                                   total_cost,
                                   history);
            }
        }
    }

    free(last_failed_prompt);
    free(line);
    pico_undo_stack_free(&undo_stack);
    csilk_json_free(history);
    ai_approval_session_cache_free(&cache);
    pico_local_runtime_shutdown();
    return 0;
}

int
pico_cli_run_interactive(int argc, char** argv)
{
    cli_opts_t opts;
    if (parse_cli_opts(argc, argv, &opts, true) != 0) {
        print_cli_usage();
        return 1;
    }
    if (opts.help) {
        print_cli_usage();
        return 0;
    }
    return run_interactive_with_opts(&opts);
}

static int
run_resume_or_fork(int argc, char** argv, bool is_fork)
{
    cli_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.cwd = ".";
    opts.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    opts.approval = AI_APPROVAL_ON_REQUEST;
    opts.max_turns = AI_CODING_DEFAULT_MAX_TURNS;
    opts.fork_session = is_fork;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage: pico-agent %s [--last | -l | <session-id>] [options]\n"
                   "Options:\n"
                   "  -C, --cd, --cwd <dir>  Workspace directory (default: .)\n"
                   "  --last, -l             %s the latest session for this workspace\n"
                   "  --add-dir <dir>        Add extra writable directory (repeatable)\n"
                   "  -s, --sandbox <mode>   read-only | workspace-write | danger-full-access\n"
                   "  -a, --approval <pol>   untrusted | on-request | on-failure | never\n"
                   "  --full-auto            Shortcut: workspace-write + on-request\n"
                   "  --auto, --yolo         Shortcut: workspace-write + never\n"
                   "  -m, --model <name>     Override model name\n"
                   "  --provider <id>        Override provider id\n"
                   "  --effort <level>       Reasoning effort: auto | low | medium | high\n"
                   "  -p, --profile <name>   Load named profile from config.json\n"
                   "  -c <key=value>         Override config setting (repeatable)\n"
                   "  --config <path>        Path to ai.json config file\n"
                   "  --plain                Use line-oriented REPL instead of TUI\n",
                   is_fork ? "fork" : "resume",
                   is_fork ? "Fork" : "Resume");
            return 0;
        } else if (strcmp(a, "--last") == 0 || strcmp(a, "-l") == 0) {
            opts.continue_latest = true;
        } else if ((strcmp(a, "--cwd") == 0 || strcmp(a, "--cd") == 0 || strcmp(a, "-C") == 0) &&
                   i + 1 < argc) {
            opts.cwd = argv[++i];
        } else if (strcmp(a, "--add-dir") == 0 && i + 1 < argc) {
            if (opts.extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS) {
                opts.extra_writable_dirs[opts.extra_writable_dir_count++] = argv[++i];
            } else {
                i++;
            }
        } else if ((strcmp(a, "--sandbox") == 0 || strcmp(a, "-s") == 0) && i + 1 < argc) {
            opts.sandbox = ai_sandbox_mode_from_string(argv[++i]);
            opts.has_sandbox = true;
        } else if ((strcmp(a, "--approval") == 0 || strcmp(a, "--ask-for-approval") == 0 ||
                    strcmp(a, "-a") == 0) &&
                   i + 1 < argc) {
            opts.approval = ai_approval_policy_from_string(argv[++i]);
            opts.has_approval = true;
        } else if (strcmp(a, "--full-auto") == 0) {
            opts.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            opts.approval = AI_APPROVAL_ON_REQUEST;
            opts.has_sandbox = true;
            opts.has_approval = true;
        } else if (strcmp(a, "--auto") == 0 || strcmp(a, "--yolo") == 0) {
            opts.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            opts.approval = AI_APPROVAL_NEVER;
            opts.has_sandbox = true;
            opts.has_approval = true;
        } else if ((strcmp(a, "--model") == 0 || strcmp(a, "-m") == 0) && i + 1 < argc) {
            opts.model = argv[++i];
        } else if (strcmp(a, "--provider") == 0 && i + 1 < argc) {
            opts.provider = argv[++i];
        } else if (strcmp(a, "--effort") == 0 && i + 1 < argc) {
            opts.reasoning_effort = argv[++i];
        } else if ((strcmp(a, "--profile") == 0 || strcmp(a, "-p") == 0) && i + 1 < argc) {
            opts.profile = argv[++i];
        } else if (strcmp(a, "-c") == 0 && i + 1 < argc && strchr(argv[i + 1], '=') != NULL) {
            if (opts.config_override_count < 32) {
                opts.config_overrides[opts.config_override_count++] = argv[++i];
            } else {
                i++;
            }
        } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            opts.config_path = argv[++i];
        } else if (strcmp(a, "--plain") == 0) {
            opts.plain = true;
        } else if (strcmp(a, "--ephemeral") == 0) {
            opts.ephemeral = true;
        } else if (!opts.resume_id && a[0] != '-') {
            opts.resume_id = a;
        } else {
            fprintf(stderr, "Unknown option: %s\n", a);
            return 1;
        }
    }
    if (!opts.resume_id && !opts.continue_latest) {
        if (!is_fork && !opts.plain && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO)) {
            opts.open_resume_picker = true;
        } else {
            opts.continue_latest = true;
        }
    }
    return run_interactive_with_opts(&opts);
}

int
pico_cli_run_resume(int argc, char** argv)
{
    return run_resume_or_fork(argc, argv, false);
}

int
pico_cli_run_fork(int argc, char** argv)
{
    return run_resume_or_fork(argc, argv, true);
}

int
pico_cli_run_sessions(int argc, char** argv)
{
    if (argc > 0 && (strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0)) {
        printf("Usage:\n"
               "  pico-agent sessions [list] [-C <dir>] [--all] [--json]\n"
               "  pico-agent sessions search <query> [-C <dir>] [--all] [--json]\n"
               "  pico-agent sessions show <id> [--json]\n"
               "  pico-agent sessions rename <id> <title>\n"
               "  pico-agent sessions delete <id>\n"
               "  pico-agent sessions export <id> [out.md]\n"
               "  pico-agent sessions prune [--days <N>] [--keep <N>] [-C <dir>] [--all] [--dry-run] [--json]\n");
        return 0;
    }

    const char* sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "list";
    int         arg_i = (argc > 0 && argv[0][0] != '-') ? 1 : 0;

    if (strcmp(sub, "list") == 0) {
        const char* cwd = ".";
        const char* branch_filter = NULL;
        bool        show_all = false;
        bool        as_json = false;
        for (int i = arg_i; i < argc; i++) {
            if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if (strcmp(argv[i], "--branch") == 0 && i + 1 < argc) {
                branch_filter = argv[++i];
            } else if (strcmp(argv[i], "--all") == 0 || strcmp(argv[i], "-a") == 0) {
                show_all = true;
            } else if (strcmp(argv[i], "--json") == 0) {
                as_json = true;
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        pico_cli_session_meta_t items[64];
        int n = pico_cli_session_list(show_all ? NULL : ws_real, items, 64);
        if (n < 0) {
            n = 0;
        }
        if (branch_filter && branch_filter[0]) {
            int kept = 0;
            for (int i = 0; i < n; i++) {
                if (strcmp(items[i].git_branch, branch_filter) == 0) {
                    if (kept != i) {
                        items[kept] = items[i];
                    }
                    kept++;
                }
            }
            n = kept;
        }
        if (as_json) {
            csilk_json_t* arr = csilk_json_array();
            for (int i = 0; i < n; i++) {
                csilk_json_t* o = csilk_json_object();
                csilk_json_add_string(o, "id", items[i].id);
                csilk_json_add_string(o, "title", items[i].title);
                csilk_json_add_string(o, "workspace_root", items[i].workspace_root);
                csilk_json_add_string(o, "model", items[i].model);
                if (items[i].git_branch[0]) {
                    csilk_json_add_string(o, "git_branch", items[i].git_branch);
                }
                if (items[i].git_commit[0]) {
                    csilk_json_add_string(o, "git_commit", items[i].git_commit);
                }
                if (items[i].forked_from[0]) {
                    csilk_json_add_string(o, "forked_from", items[i].forked_from);
                }
                csilk_json_add_int(o, "message_count", items[i].message_count);
                csilk_json_add_int(o, "total_tokens", items[i].total_tokens);
                csilk_json_add_int(o, "created_at", items[i].created_at);
                csilk_json_add_int(o, "updated_at", items[i].updated_at);
                csilk_json_array_append(arr, o);
            }
            char* s = csilk_json_serialize_pretty(arr, NULL);
            csilk_json_free(arr);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
            return 0;
        }
        if (n == 0) {
            printf("No saved sessions found.\n");
            return 0;
        }
        for (int i = 0; i < n; i++) {
            if (items[i].git_branch[0]) {
                printf("%-22s  msgs=%-3d  tok=%-7d  [%-12s]  %s\n",
                       items[i].id,
                       items[i].message_count,
                       items[i].total_tokens,
                       items[i].git_branch,
                       items[i].title[0] ? items[i].title : "(untitled)");
            } else {
                printf("%-22s  msgs=%-3d  tok=%-7d  %s\n",
                       items[i].id,
                       items[i].message_count,
                       items[i].total_tokens,
                       items[i].title[0] ? items[i].title : "(untitled)");
            }
        }
        return 0;
    }

    if (strcmp(sub, "search") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent sessions search <query> [-C <dir>] [--all] [--json]\n");
            return 1;
        }
        const char* query = argv[1];
        const char* cwd = ".";
        bool        show_all = false;
        bool        as_json = false;
        for (int i = 2; i < argc; i++) {
            if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if (strcmp(argv[i], "--all") == 0 || strcmp(argv[i], "-a") == 0) {
                show_all = true;
            } else if (strcmp(argv[i], "--json") == 0) {
                as_json = true;
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        pico_cli_session_meta_t items[64];
        int n = pico_cli_session_list(show_all ? NULL : ws_real, items, 64);
        if (n < 0) n = 0;

        csilk_json_t* arr = as_json ? csilk_json_array() : NULL;
        int matched = 0;
        for (int i = 0; i < n; i++) {
            const char* matched_in = NULL;
            if (strcasestr(items[i].title, query) != NULL) {
                matched_in = "title";
            } else if (strcasestr(items[i].id, query) != NULL) {
                matched_in = "id";
            } else if (strcasestr(items[i].workspace_root, query) != NULL) {
                matched_in = "workspace";
            } else {
                pico_cli_session_meta_t m2;
                csilk_json_t*           hist = NULL;
                if (pico_cli_session_load(items[i].id, &m2, &hist) == 0 && hist) {
                    size_t mc = csilk_json_array_size(hist);
                    for (size_t mi = 0; mi < mc; mi++) {
                        const csilk_json_t* msg = csilk_json_array_get(hist, mi);
                        const char* content = msg ? csilk_json_get_string(msg, "content") : NULL;
                        if (content && strcasestr(content, query) != NULL) {
                            matched_in = "message";
                            break;
                        }
                    }
                }
                csilk_json_free(hist);
            }
            if (!matched_in) {
                continue;
            }
            matched++;
            if (as_json) {
                csilk_json_t* o = csilk_json_object();
                csilk_json_add_string(o, "id", items[i].id);
                csilk_json_add_string(o, "title", items[i].title);
                csilk_json_add_string(o, "workspace_root", items[i].workspace_root);
                csilk_json_add_int(o, "message_count", items[i].message_count);
                csilk_json_add_int(o, "total_tokens", items[i].total_tokens);
                csilk_json_add_int(o, "updated_at", items[i].updated_at);
                csilk_json_add_string(o, "matched_in", matched_in);
                csilk_json_array_append(arr, o);
            } else {
                printf("%-22s  [%s]  msgs=%-3d  %s\n",
                       items[i].id,
                       matched_in,
                       items[i].message_count,
                       items[i].title[0] ? items[i].title : "(untitled)");
            }
        }
        if (as_json) {
            char* s = csilk_json_serialize_pretty(arr, NULL);
            csilk_json_free(arr);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
        } else if (matched == 0) {
            printf("No sessions matching '%s'.\n", query);
        }
        return 0;
    }

    if (strcmp(sub, "prune") == 0) {
        const char* cwd = ".";
        bool        show_all = false;
        bool        dry_run = false;
        bool        as_json = false;
        bool        has_days = false;
        int         days_n = 0;
        bool        has_keep = false;
        int         keep_n = 0;
        for (int i = arg_i; i < argc; i++) {
            if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if (strcmp(argv[i], "--all") == 0 || strcmp(argv[i], "-a") == 0) {
                show_all = true;
            } else if (strcmp(argv[i], "--dry-run") == 0 || strcmp(argv[i], "-n") == 0) {
                dry_run = true;
            } else if (strcmp(argv[i], "--json") == 0) {
                as_json = true;
            } else if (strcmp(argv[i], "--days") == 0 && i + 1 < argc) {
                days_n = atoi(argv[++i]);
                has_days = (days_n >= 0);
            } else if (strcmp(argv[i], "--keep") == 0 && i + 1 < argc) {
                keep_n = atoi(argv[++i]);
                has_keep = (keep_n >= 0);
            }
        }
        if (!has_days && !has_keep) {
            fprintf(stderr, "Usage: pico-agent sessions prune [--days <N>] [--keep <N>] [-C <dir>] [--all] [--dry-run] [--json]\n");
            return 1;
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        pico_cli_session_meta_t items[128];
        int n = pico_cli_session_list(show_all ? NULL : ws_real, items, 128);
        if (n < 0) n = 0;
        int64_t now = (int64_t)time(NULL);
        csilk_json_t* pruned_ids = as_json ? csilk_json_array() : NULL;
        int pruned_cnt = 0;
        int kept_cnt = 0;
        for (int i = 0; i < n; i++) {
            bool drop = false;
            if (has_keep && i >= keep_n) {
                drop = true;
            }
            if (has_days && items[i].updated_at > 0 &&
                (now - items[i].updated_at) >= (int64_t)days_n * 86400LL) {
                drop = true;
            }
            if (!drop) {
                kept_cnt++;
                continue;
            }
            if (!dry_run) {
                if (pico_cli_session_delete(items[i].id) != 0) {
                    kept_cnt++;
                    continue;
                }
            }
            pruned_cnt++;
            if (as_json) {
                csilk_json_array_append(pruned_ids, csilk_json_string_new(items[i].id));
            }
        }
        if (as_json) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_bool(o, "dry_run", dry_run);
            csilk_json_add_int(o, "pruned_count", pruned_cnt);
            csilk_json_add_int(o, "kept_count", kept_cnt);
            csilk_json_add_array(o, "pruned_ids", pruned_ids);
            char* s = csilk_json_serialize_pretty(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
        } else {
            printf("%s %d session(s) (kept %d).\n",
                   dry_run ? "Would prune" : "Pruned",
                   pruned_cnt,
                   kept_cnt);
        }
        return 0;
    }

    if (strcmp(sub, "show") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent sessions show <id> [--json]\n");
            return 1;
        }
        const char* sid = argv[1];
        bool        as_json = false;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--json") == 0) {
                as_json = true;
            }
        }
        pico_cli_session_meta_t meta;
        csilk_json_t*           hist = NULL;
        if (pico_cli_session_load(sid, &meta, &hist) != 0 || !hist) {
            csilk_json_free(hist);
            fprintf(stderr, "Error: session not found: %s\n", sid);
            return 1;
        }
        if (as_json) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "id", meta.id);
            csilk_json_add_string(o, "title", meta.title);
            csilk_json_add_string(o, "workspace_root", meta.workspace_root);
            csilk_json_add_string(o, "provider", meta.provider);
            csilk_json_add_string(o, "model", meta.model);
            csilk_json_add_string(o, "sandbox", ai_sandbox_mode_to_string(meta.sandbox));
            csilk_json_add_string(o, "approval", ai_approval_policy_to_string(meta.approval));
            csilk_json_add_int(o, "message_count", meta.message_count);
            csilk_json_add_int(o, "total_tokens", meta.total_tokens);
            csilk_json_add_array(o, "messages", hist);
            char* s = csilk_json_serialize_pretty(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
            return 0;
        }
        printf("id:        %s\ntitle:     %s\nworkspace: %s\nmodel:     %s / %s\nmessages:  %d\ntokens:    %d\n",
               meta.id,
               meta.title[0] ? meta.title : "(untitled)",
               meta.workspace_root,
               meta.provider,
               meta.model,
               meta.message_count,
               meta.total_tokens);
        csilk_json_free(hist);
        return 0;
    }

    if (strcmp(sub, "rename") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: pico-agent sessions rename <id> <title>\n");
            return 1;
        }
        if (pico_cli_session_rename(argv[1], argv[2]) != 0) {
            fprintf(stderr, "Error: failed to rename session: %s\n", argv[1]);
            return 1;
        }
        printf("Renamed session '%s' -> '%s'\n", argv[1], argv[2]);
        return 0;
    }

    if (strcmp(sub, "delete") == 0 || strcmp(sub, "rm") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent sessions delete <id>\n");
            return 1;
        }
        if (pico_cli_session_delete(argv[1]) != 0) {
            fprintf(stderr, "Error: failed to delete session: %s\n", argv[1]);
            return 1;
        }
        printf("Deleted session '%s'\n", argv[1]);
        return 0;
    }

    if (strcmp(sub, "export") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent sessions export <id> [out.md]\n");
            return 1;
        }
        pico_cli_session_meta_t meta;
        csilk_json_t*           hist = NULL;
        if (pico_cli_session_load(argv[1], &meta, &hist) != 0 || !hist) {
            csilk_json_free(hist);
            fprintf(stderr, "Error: session not found: %s\n", argv[1]);
            return 1;
        }
        char out_path[PATH_MAX];
        if (argc >= 3 && argv[2][0]) {
            snprintf(out_path, sizeof(out_path), "%s", argv[2]);
        } else {
            snprintf(out_path, sizeof(out_path), "pico-session-%s.md", meta.id);
        }
        int rc = pico_cli_export_markdown(out_path, meta.workspace_root, meta.model, hist);
        csilk_json_free(hist);
        if (rc != 0) {
            fprintf(stderr, "Error: failed to export session to %s\n", out_path);
            return 1;
        }
        printf("Exported session '%s' to %s\n", meta.id, out_path);
        return 0;
    }

    fprintf(stderr, "Unknown sessions subcommand: %s\n", sub);
    return 1;
}

int
pico_cli_run_review(int argc, char** argv)
{
    cli_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.cwd = ".";
    opts.sandbox = AI_SANDBOX_READ_ONLY;
    opts.approval = AI_APPROVAL_ON_REQUEST;
    opts.has_sandbox = true;
    opts.has_approval = true;
    opts.max_turns = AI_CODING_DEFAULT_MAX_TURNS;

    const char* base_ref = NULL;
    const char* commit_sha = NULL;
    const char* review_title = NULL;
    bool        uncommitted = false;
    const char* custom_note = NULL;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage: pico-agent review [--uncommitted | --base <ref> | --commit <sha>] [options] [instructions]\n"
                   "Options:\n"
                   "  --uncommitted          Review staged, unstaged, and untracked changes (default)\n"
                   "  --base <ref>           Review changes against a base branch/ref\n"
                   "  --commit <sha>         Review changes introduced by a single commit\n"
                   "  --title <title>        Optional review title header\n"
                   "  -C, --cd, --cwd <dir>  Workspace directory (default: .)\n"
                   "  -m, --model <name>     Override model name\n"
                   "  --provider <id>        Override provider id\n"
                   "  --effort <level>       Reasoning effort: auto | low | medium | high\n"
                   "  -p, --profile <name>   Load named profile from config.json\n"
                   "  -c <key=value>         Override config setting (repeatable)\n"
                   "  --config <path>        Path to ai.json config file\n"
                   "  -o, --output-last-message <file>\n"
                   "                         Write final review report to file\n"
                   "  --thinking             Enable reasoning/thinking output\n"
                   "  --json                 Emit NDJSON events on stdout\n"
                   "  --max-turns <n>        Max agent iterations (default: %d)\n",
                   AI_CODING_DEFAULT_MAX_TURNS);
            return 0;
        } else if (strcmp(a, "--base") == 0 && i + 1 < argc) {
            base_ref = argv[++i];
        } else if (strcmp(a, "--commit") == 0 && i + 1 < argc) {
            commit_sha = argv[++i];
        } else if (strcmp(a, "--title") == 0 && i + 1 < argc) {
            review_title = argv[++i];
        } else if (strcmp(a, "--uncommitted") == 0) {
            uncommitted = true;
        } else if ((strcmp(a, "--cwd") == 0 || strcmp(a, "--cd") == 0 || strcmp(a, "-C") == 0) &&
                   i + 1 < argc) {
            opts.cwd = argv[++i];
        } else if ((strcmp(a, "--model") == 0 || strcmp(a, "-m") == 0) && i + 1 < argc) {
            opts.model = argv[++i];
        } else if (strcmp(a, "--provider") == 0 && i + 1 < argc) {
            opts.provider = argv[++i];
        } else if (strcmp(a, "--effort") == 0 && i + 1 < argc) {
            opts.reasoning_effort = argv[++i];
        } else if ((strcmp(a, "--profile") == 0 || strcmp(a, "-p") == 0) && i + 1 < argc) {
            opts.profile = argv[++i];
        } else if (strcmp(a, "-c") == 0 && i + 1 < argc && strchr(argv[i + 1], '=') != NULL) {
            if (opts.config_override_count < 32) {
                opts.config_overrides[opts.config_override_count++] = argv[++i];
            } else {
                i++;
            }
        } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            opts.config_path = argv[++i];
        } else if ((strcmp(a, "--output-last-message") == 0 || strcmp(a, "-o") == 0) &&
                   i + 1 < argc) {
            opts.output_last_message = argv[++i];
        } else if (strcmp(a, "--max-turns") == 0 && i + 1 < argc) {
            int mt = atoi(argv[++i]);
            if (mt > 0 && mt <= AI_CODING_MAX_TURNS_LIMIT) {
                opts.max_turns = mt;
                opts.has_max_turns = true;
            }
        } else if (strcmp(a, "--json") == 0) {
            opts.json_output = true;
        } else if (strcmp(a, "--thinking") == 0) {
            opts.enable_thinking = true;
            opts.has_thinking = true;
        } else if (strcmp(a, "--search") == 0 || strcmp(a, "--web-search") == 0) {
            opts.enable_web_search = true;
            opts.has_web_search = true;
        } else if (!custom_note && a[0] != '-') {
            custom_note = a;
        } else {
            fprintf(stderr, "Unknown option: %s\n", a);
            return 1;
        }
    }
    int mode_flags = (uncommitted ? 1 : 0) + ((base_ref && base_ref[0]) ? 1 : 0) +
                     ((commit_sha && commit_sha[0]) ? 1 : 0);
    if (mode_flags > 1) {
        fprintf(stderr, "Error: --uncommitted, --base, and --commit are mutually exclusive\n");
        return 1;
    }

    char ws_real[PATH_MAX];
    if (!realpath(opts.cwd, ws_real)) {
        fprintf(stderr, "Error: workspace directory does not exist: %s\n", opts.cwd);
        return 1;
    }

    char err_buf[256] = {0};
    if (pico_local_runtime_init(opts.config_path, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: %s\n", err_buf[0] ? err_buf : "local runtime init failed");
        return 1;
    }

    pico_coding_config_t cfg;
    apply_layered_config(ws_real, &opts, &cfg);
    /* Force read-only sandbox for code review */
    opts.sandbox = AI_SANDBOX_READ_ONLY;

    char git_cmd[PATH_MAX + 256];
    char escaped[PATH_MAX];
    if (commit_sha && commit_sha[0]) {
        if (!shell_escape_single_quoted(commit_sha, escaped, sizeof(escaped))) {
            pico_local_runtime_shutdown();
            return 1;
        }
        snprintf(git_cmd, sizeof(git_cmd), "git show --stat --patch %s", escaped);
    } else if (base_ref && base_ref[0]) {
        if (!shell_escape_single_quoted(base_ref, escaped, sizeof(escaped))) {
            pico_local_runtime_shutdown();
            return 1;
        }
        snprintf(git_cmd, sizeof(git_cmd), "git diff --stat %s...HEAD && git diff %s...HEAD", escaped, escaped);
    } else {
        snprintf(git_cmd,
                 sizeof(git_cmd),
                 "git status --short && git diff HEAD; "
                 "un=$(git ls-files --others --exclude-standard | head -n 20); "
                 "if [ -n \"$un\" ]; then "
                 "printf '\\n=== UNTRACKED FILES (preview) ===\\n'; "
                 "for f in $un; do "
                 "printf '\\n--- untracked: %%s ---\\n' \"$f\"; "
                 "head -c 1024 \"$f\" 2>/dev/null || true; "
                 "done | head -c 12288; "
                 "fi");
    }

    coding_shell_result_t sres;
    coding_shell_run(ws_real, NULL, git_cmd, AI_SANDBOX_READ_ONLY, false, 8000, NULL, NULL, NULL, &sres);
    const char* diff_text = (sres.stdout_buf && sres.stdout_buf[0]) ? sres.stdout_buf : "(empty diff)";
    size_t      full_dlen = strlen(diff_text);
    bool        diff_trunc = full_dlen > 48000;
    size_t      dlen = diff_trunc ? 48000 : full_dlen;
    size_t      pcap = dlen + 1280;
    char*       prompt = (char*)malloc(pcap);
    if (!prompt) {
        coding_shell_result_free(&sres);
        pico_local_runtime_shutdown();
        return 1;
    }
    snprintf(prompt,
             pcap,
             "Perform a thorough, high-signal code review of the changes below.%s%s\n"
             "Focus on correctness bugs, security issues, edge cases, regressions, and missing tests.\n"
             "Cite concrete file paths and line numbers. Do NOT modify any files.\n%s%s\n"
             "Git diff:\n```diff\n%.*s\n```\n%s",
             review_title ? "\nTitle: " : "",
             review_title ? review_title : "",
             custom_note ? "\nAdditional instructions: " : "",
             custom_note ? custom_note : "",
             (int)dlen,
             diff_text,
             diff_trunc ? "[diff truncated at 48KB; use read_file / shell_exec to inspect remaining files]\n" : "");
    coding_shell_result_free(&sres);

    ai_approval_session_cache_t cache;
    ai_approval_session_cache_init(&cache);
    csilk_json_t* history = csilk_json_array();
    char*         last_msg = NULL;
    g_cli_verbose = opts.verbose;
    int           rc = run_single_turn(ws_real,
                                       NULL,
                                       0,
                                       AI_SANDBOX_READ_ONLY,
                                       AI_APPROVAL_ON_REQUEST,
                                       opts.provider,
                                       opts.model,
                                       opts.reasoning_effort,
                                       opts.max_turns,
                                       opts.enable_thinking,
                                       opts.enable_web_search,
                                       NULL,
                                       0,
                                       opts.json_output,
                                       &cache,
                                       NULL,
                                       &history,
                                       prompt,
                                       false,
                                       NULL,
                                       &last_msg);
    if (opts.output_last_message && opts.output_last_message[0] && last_msg) {
        if (write_output_file_atomic(opts.output_last_message, last_msg) != 0) {
            fprintf(stderr, "Error: failed to write --output-last-message: %s\n", opts.output_last_message);
            rc = 1;
        }
    }
    coding_hooks_run_stop(ws_real,
                          "",
                          rc == 0 ? "ok" : "error",
                          0,
                          last_msg ? last_msg : "");
    if (cfg.notify_cmd[0]) {
        pico_cli_fire_notify(cfg.notify_cmd,
                             "",
                             ws_real,
                             rc == 0 ? "ok" : "error",
                             0,
                             last_msg ? last_msg : "",
                             true);
    }
    free(last_msg);
    free(prompt);
    csilk_json_free(history);
    ai_approval_session_cache_free(&cache);
    pico_local_runtime_shutdown();
    return rc;
}

int
pico_cli_run_mcp(int argc, char** argv)
{
    if (argc > 0 && (strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0)) {
        printf("Usage:\n"
               "  pico-agent mcp [list] [--cwd <dir>]\n"
               "  pico-agent mcp add <name> [--env KEY=VAL]... [--header \"K: V\"]... [--bearer-env VAR] [--timeout <ms>] --url <url>\n"
               "  pico-agent mcp add <name> [--env KEY=VAL]... [--timeout <ms>] [--] <command> [args...]\n"
               "  pico-agent mcp get <name> [-C <dir>] [--json]\n"
               "  pico-agent mcp enable <name>\n"
               "  pico-agent mcp disable <name>\n"
               "  pico-agent mcp remove <name>\n"
               "  pico-agent mcp test <name> [--cwd <dir>]\n"
               "  pico-agent mcp tools <name> [-C <dir>] [--json]\n"
               "  pico-agent mcp resources [name] [-C <dir>] [--json]\n"
               "  pico-agent mcp read-resource <name> <uri> [-C <dir>]\n");
        return 0;
    }

    const char* sub = (argc > 0) ? argv[0] : "list";
    if (strcmp(sub, "list") == 0) {
        const char* cwd = ".";
        for (int i = 1; i < argc; i++) {
            if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        coding_local_mcp_server_info_t items[32];
        size_t                         n = coding_local_mcp_list_servers(ws_real, items, 32);
        if (n == 0) {
            printf("No local MCP servers configured.\n");
            return 0;
        }
        for (size_t i = 0; i < n; i++) {
            printf("%-18s %-6s %-8s %s\n",
                   items[i].name,
                   items[i].transport,
                   items[i].enabled ? "enabled" : "disabled",
                   items[i].target);
        }
        return 0;
    }

    if (strcmp(sub, "add") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: pico-agent mcp add <name> [--env K=V] [--header 'K: V'] [--bearer-env VAR] [--timeout ms] (--url <url> | <command> [args...])\n");
            return 1;
        }
        const char* name = argv[1];
        const char* env_kvs[16];
        size_t      env_cnt = 0;
        const char* hdr_kvs[16];
        char        bearer_buf[16][256];
        size_t      hdr_cnt = 0;
        int         timeout_ms = 15000;
        const char* url = NULL;
        int         cmd_idx = 2;
        while (cmd_idx < argc) {
            const char* a = argv[cmd_idx];
            if (strcmp(a, "--") == 0) {
                cmd_idx++;
                break;
            } else if (strcmp(a, "--env") == 0 && cmd_idx + 1 < argc) {
                if (env_cnt < 16) {
                    env_kvs[env_cnt++] = argv[++cmd_idx];
                } else {
                    cmd_idx++;
                }
            } else if (strcmp(a, "--header") == 0 && cmd_idx + 1 < argc) {
                if (hdr_cnt < 16) {
                    hdr_kvs[hdr_cnt++] = argv[++cmd_idx];
                } else {
                    cmd_idx++;
                }
            } else if (strcmp(a, "--bearer-env") == 0 && cmd_idx + 1 < argc) {
                const char* vname = argv[++cmd_idx];
                if (hdr_cnt < 16 && vname && vname[0]) {
                    snprintf(bearer_buf[hdr_cnt], sizeof(bearer_buf[0]), "Authorization: Bearer ${%s}", vname);
                    hdr_kvs[hdr_cnt] = bearer_buf[hdr_cnt];
                    hdr_cnt++;
                }
            } else if (strcmp(a, "--timeout") == 0 && cmd_idx + 1 < argc) {
                timeout_ms = atoi(argv[++cmd_idx]);
            } else if (strcmp(a, "--url") == 0 && cmd_idx + 1 < argc) {
                url = argv[++cmd_idx];
            } else {
                break;
            }
            cmd_idx++;
        }
        char err_buf[256] = {0};
        if (url && url[0]) {
            if (coding_local_mcp_add_server_ex(name, url, NULL, 0, true, env_kvs, env_cnt, hdr_kvs, hdr_cnt, timeout_ms, err_buf, sizeof(err_buf)) != 0) {
                fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to add MCP server");
                return 1;
            }
            printf("Added HTTP MCP server '%s' (%s)\n", name, url);
            return 0;
        }
        if (cmd_idx >= argc) {
            fprintf(stderr, "Error: command or --url is required\n");
            return 1;
        }
        const char*        cmd = argv[cmd_idx];
        const char* const* args = (cmd_idx + 1 < argc) ? (const char* const*)(argv + cmd_idx + 1) : NULL;
        size_t             arg_cnt = (cmd_idx + 1 < argc) ? (size_t)(argc - (cmd_idx + 1)) : 0;
        if (coding_local_mcp_add_server_ex(name, cmd, args, arg_cnt, false, env_kvs, env_cnt, hdr_kvs, hdr_cnt, timeout_ms, err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to add MCP server");
            return 1;
        }
        printf("Added stdio MCP server '%s' (%s)\n", name, cmd);
        return 0;
    }

    if (strcmp(sub, "get") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent mcp get <name> [-C <dir>] [--json]\n");
            return 1;
        }
        const char* name = argv[1];
        const char* cwd = ".";
        for (int i = 2; i < argc; i++) {
            if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        char* json = coding_local_mcp_get_server_json(ws_real, name);
        if (!json) {
            fprintf(stderr, "Error: MCP server '%s' not found\n", name);
            return 1;
        }
        printf("%s\n", json);
        free(json);
        return 0;
    }

    if (strcmp(sub, "enable") == 0 || strcmp(sub, "disable") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent mcp %s <name>\n", sub);
            return 1;
        }
        bool en = (strcmp(sub, "enable") == 0);
        char err_buf[256] = {0};
        if (coding_local_mcp_set_enabled(argv[1], en, err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to toggle MCP server");
            return 1;
        }
        printf("%s MCP server '%s'\n", en ? "Enabled" : "Disabled", argv[1]);
        return 0;
    }

    if (strcmp(sub, "remove") == 0 || strcmp(sub, "rm") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent mcp remove <name>\n");
            return 1;
        }
        char err_buf[256] = {0};
        if (coding_local_mcp_remove_server(argv[1], err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to remove MCP server");
            return 1;
        }
        printf("Removed MCP server '%s'\n", argv[1]);
        return 0;
    }

    if (strcmp(sub, "test") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent mcp test <name> [--cwd <dir>]\n");
            return 1;
        }
        const char* name = argv[1];
        const char* cwd = ".";
        for (int i = 2; i < argc; i++) {
            if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        size_t tcnt = 0;
        char   err_buf[256] = {0};
        if (coding_local_mcp_test_server(ws_real, name, &tcnt, err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "MCP test failed");
            return 1;
        }
        printf("MCP server '%s' OK (%zu tool(s) discovered)\n", name, tcnt);
        return 0;
    }

    if (strcmp(sub, "tools") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent mcp tools <name> [-C <dir>] [--json]\n");
            return 1;
        }
        const char* name = argv[1];
        const char* cwd = ".";
        bool        as_json = false;
        for (int i = 2; i < argc; i++) {
            if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if (strcmp(argv[i], "--json") == 0) {
                as_json = true;
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        char   names[64][128];
        size_t tcnt = coding_local_mcp_list_server_tools(ws_real, name, names, 64);
        if (as_json) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "server", name);
            csilk_json_t* arr = csilk_json_array();
            for (size_t i = 0; i < tcnt; i++) {
                csilk_json_array_append(arr, csilk_json_string_new(names[i]));
            }
            csilk_json_add_array(o, "tools", arr);
            char* s = csilk_json_serialize_pretty(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
            return 0;
        }
        if (tcnt == 0) {
            printf("No tools discovered for MCP server '%s'.\n", name);
            return 0;
        }
        for (size_t i = 0; i < tcnt; i++) {
            printf("%s\n", names[i]);
        }
        return 0;
    }

    if (strcmp(sub, "resources") == 0) {
        const char* server_filter = NULL;
        const char* cwd = ".";
        bool        as_json = false;
        for (int i = 1; i < argc; i++) {
            if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if (strcmp(argv[i], "--json") == 0) {
                as_json = true;
            } else if (argv[i][0] != '-' && !server_filter) {
                server_filter = argv[i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        char  err_buf[256] = {0};
        char* rjson = coding_local_mcp_list_resources(ws_real, server_filter, err_buf, sizeof(err_buf));
        if (!rjson) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to list MCP resources");
            return 1;
        }
        if (as_json) {
            printf("%s\n", rjson);
            free(rjson);
            return 0;
        }
        csilk_json_t* doc = csilk_json_parse(rjson);
        free(rjson);
        const csilk_json_t* items = doc ? csilk_json_get_array(doc, "resources") : NULL;
        size_t cnt = items ? csilk_json_array_size(items) : 0;
        if (cnt == 0) {
            printf("No MCP resources found.\n");
        } else {
            for (size_t i = 0; i < cnt; i++) {
                const csilk_json_t* it = csilk_json_array_get(items, i);
                const char* sv = it ? csilk_json_get_string(it, "server") : "";
                const char* uri = it ? csilk_json_get_string(it, "uri") : "";
                const char* nm = it ? csilk_json_get_string(it, "name") : "";
                const char* mt = it ? csilk_json_get_string(it, "mimeType") : "";
                printf("%-16s  %s  %s%s%s\n",
                       sv ? sv : "",
                       uri ? uri : "",
                       nm ? nm : "",
                       (mt && mt[0]) ? "  " : "",
                       mt ? mt : "");
            }
        }
        csilk_json_free(doc);
        return 0;
    }

    if (strcmp(sub, "read-resource") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: pico-agent mcp read-resource <server> <uri> [-C <dir>]\n");
            return 1;
        }
        const char* srv_name = argv[1];
        const char* uri = argv[2];
        const char* cwd = ".";
        for (int i = 3; i < argc; i++) {
            if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        char  err_buf[256] = {0};
        char* body = coding_local_mcp_read_resource(ws_real, srv_name, uri, err_buf, sizeof(err_buf));
        if (!body) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to read MCP resource");
            return 1;
        }
        printf("%s\n", body);
        free(body);
        return 0;
    }

    fprintf(stderr, "Unknown mcp subcommand: %s\n", sub);
    return 1;
}

static bool
get_pico_home_cli(char* out, size_t cap)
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

static int
ensure_dir_cli(const char* path)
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

int
pico_cli_run_sandbox(int argc, char** argv)
{
    const char*       cwd = ".";
    const char*       extra_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t            extra_cnt = 0;
    ai_sandbox_mode_t sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    bool              allow_network = false;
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
            printf("Usage: pico-agent sandbox [-C <dir>] [--add-dir <dir>] [-s <mode>] [--allow-network] [--env-policy <core|all|none>] [--timeout-ms <ms>] [-v] [--] <command...>\n");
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
        } else if (strcmp(a, "--allow-network") == 0) {
            allow_network = true;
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

    if (cmd_start < 0 || cmd_start >= argc) {
        fprintf(stderr, "Usage: pico-agent sandbox [options] -- <command...>\n");
        return 1;
    }

    char ws_real[PATH_MAX];
    if (!realpath(cwd, ws_real)) {
        fprintf(stderr, "Error: workspace directory does not exist: %s\n", cwd);
        return 1;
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
            if (!shell_escape_single_quoted(argv[i], esc, sizeof(esc))) {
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

    pico_coding_config_t cfg;
    pico_coding_config_load(ws_real, NULL, &cfg);
    if (!allow_network && cfg.has_sandbox_network && cfg.sandbox_network_access) {
        allow_network = true;
    }
    if (env_policy_s && env_policy_s[0]) {
        cfg.env_policy.mode = ai_env_policy_mode_from_string(env_policy_s);
    }
    coding_shell_env_policy_set(&cfg.env_policy);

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
                        shell_print_chunk,
                        NULL,
                        &sres);
    if (verbose) {
        fprintf(stderr,
                "[sandbox] backend=%s mode=%s net=%s env=%s exit=%d\n",
                sres.sandbox_backend,
                ai_sandbox_mode_to_string(sandbox),
                allow_network ? "allow" : "blocked",
                ai_env_policy_mode_to_string(cfg.env_policy.mode),
                sres.exit_code);
    }
    int rc = sres.timed_out ? 124 : sres.exit_code;
    coding_shell_result_free(&sres);
    coding_shell_env_policy_reset();
    return rc;
}

int
pico_cli_run_config(int argc, char** argv)
{
    if (argc > 0 && (strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0)) {
        printf("Usage:\n"
               "  pico-agent config [show] [-C <dir>] [-p <profile>] [--json]\n"
               "  pico-agent config get <key> [-C <dir>] [-p <profile>]\n"
               "  pico-agent config set <key> <value> [--workspace] [-C <dir>]\n"
               "  pico-agent config unset <key> [--workspace] [-C <dir>]\n"
               "  pico-agent config trust|untrust [-C <dir>]\n"
               "  pico-agent config rules [list | add <allow|prompt|forbid> <prefix> [--workspace] | remove <prefix> [--workspace]] [-C <dir>]\n"
               "  pico-agent config profiles [-C <dir>]\n");
        return 0;
    }

    const char* sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "show";
    int         arg_i = (argc > 0 && argv[0][0] != '-') ? 1 : 0;

    if (strcmp(sub, "trust") == 0 || strcmp(sub, "untrust") == 0) {
        const char* cwd = ".";
        for (int i = arg_i; i < argc; i++) {
            if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            fprintf(stderr, "Error: workspace directory does not exist: %s\n", cwd);
            return 1;
        }
        bool trusted = (strcmp(sub, "trust") == 0);
        char err_buf[256] = {0};
        if (pico_coding_config_set_trust(ws_real, trusted, err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to update trust");
            return 1;
        }
        printf("Workspace %s marked as %s\n", ws_real, trusted ? "trusted" : "untrusted");
        return 0;
    }

    if (strcmp(sub, "get") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent config get <key> [-C <dir>] [-p <profile>]\n");
            return 1;
        }
        const char* key = argv[1];
        const char* cwd = ".";
        const char* profile = NULL;
        for (int i = 2; i < argc; i++) {
            if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--profile") == 0) && i + 1 < argc) {
                profile = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        pico_coding_config_t cfg;
        pico_coding_config_load(ws_real, profile, &cfg);
        if (strcmp(key, "model") == 0) printf("%s\n", cfg.model);
        else if (strcmp(key, "provider") == 0) printf("%s\n", cfg.provider);
        else if (strcmp(key, "profile") == 0) printf("%s\n", cfg.profile);
        else if (strcmp(key, "effort") == 0 || strcmp(key, "reasoning_effort") == 0) printf("%s\n", cfg.reasoning_effort[0] ? cfg.reasoning_effort : "auto");
        else if (strcmp(key, "sandbox") == 0 || strcmp(key, "sandbox_mode") == 0) printf("%s\n", ai_sandbox_mode_to_string(cfg.has_sandbox ? cfg.sandbox : AI_SANDBOX_WORKSPACE_WRITE));
        else if (strcmp(key, "approval") == 0 || strcmp(key, "approval_policy") == 0) printf("%s\n", ai_approval_policy_to_string(cfg.has_approval ? cfg.approval : AI_APPROVAL_ON_REQUEST));
        else if (strcmp(key, "web_search") == 0) printf("%s\n", (cfg.has_web_search && cfg.web_search) ? "true" : "false");
        else if (strcmp(key, "bell") == 0) printf("%s\n", (cfg.has_bell && cfg.bell) ? "true" : "false");
        else if (strcmp(key, "tui_mouse_scroll") == 0) printf("%s\n", cfg.tui_mouse_scroll ? "true" : "false");
        else if (strcmp(key, "sandbox_network_access") == 0 ||
                 strcmp(key, "sandbox_workspace_write.network_access") == 0)
            printf("%s\n", (cfg.has_sandbox_network && cfg.sandbox_network_access) ? "true" : "false");
        else if (strcmp(key, "project_doc_max_bytes") == 0)
            printf("%d\n", cfg.project_doc_max_bytes > 0 ? cfg.project_doc_max_bytes : 32768);
        else if (strcmp(key, "model_verbosity") == 0)
            printf("%s\n", cfg.model_verbosity[0] ? cfg.model_verbosity : "default");
        else if (strcmp(key, "history_persistence") == 0 ||
                 strcmp(key, "history.persistence") == 0)
            printf("%s\n", cfg.history_disabled ? "none" : "save-all");
        else if (strcmp(key, "notify") == 0) printf("%s\n", cfg.notify_cmd);
        else if (strcmp(key, "max_turns") == 0) printf("%d\n", cfg.max_turns > 0 ? cfg.max_turns : AI_CODING_DEFAULT_MAX_TURNS);
        else if (strcmp(key, "context_window") == 0) printf("%d\n", cfg.context_window > 0 ? cfg.context_window : 128000);
        else if (strcmp(key, "auto_compact_pct") == 0) printf("%d\n", cfg.auto_compact_pct == 0 ? 80 : (cfg.auto_compact_pct < 0 ? 0 : cfg.auto_compact_pct));
        else if (strcmp(key, "env_policy") == 0 || strcmp(key, "shell_environment_policy") == 0) printf("%s\n", ai_env_policy_mode_to_string(cfg.env_policy.mode));
        else if (strcmp(key, "trust_level") == 0) printf("%s\n", cfg.workspace_trust_level[0] ? cfg.workspace_trust_level : "unset");
        else {
            fprintf(stderr, "Error: unknown config key: %s\n", key);
            return 1;
        }
        return 0;
    }

    if (strcmp(sub, "unset") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent config unset <key> [--workspace] [-C <dir>]\n");
            return 1;
        }
        const char* key = argv[1];
        const char* cwd = ".";
        bool        use_ws = false;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--workspace") == 0) {
                use_ws = true;
            } else if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char base_dir[PATH_MAX + 32];
        if (use_ws) {
            char ws_real[PATH_MAX];
            if (!realpath(cwd, ws_real)) {
                fprintf(stderr, "Error: workspace directory does not exist: %s\n", cwd);
                return 1;
            }
            snprintf(base_dir, sizeof(base_dir), "%s/.pico-agent", ws_real);
        } else if (!get_pico_home_cli(base_dir, sizeof(base_dir))) {
            return 1;
        }
        char cfg_path[PATH_MAX + 64];
        snprintf(cfg_path, sizeof(cfg_path), "%s/config.json", base_dir);
        char*         raw = read_file_text_simple(cfg_path);
        csilk_json_t* doc = raw ? csilk_json_parse(raw) : NULL;
        free(raw);
        if (!doc || !csilk_json_is_object(doc)) {
            csilk_json_free(doc);
            printf("Key '%s' not set.\n", key);
            return 0;
        }
        csilk_json_t* next = csilk_json_object();
        bool          removed = false;
        size_t        n = csilk_json_object_size(doc);
        for (size_t i = 0; i < n; i++) {
            const char*         k = csilk_json_object_key(doc, i);
            const csilk_json_t* v = csilk_json_object_val(doc, i);
            if (!k || !v) {
                continue;
            }
            if (strcmp(k, key) == 0 ||
                (strcmp(key, "env_policy") == 0 && strcmp(k, "shell_environment_policy") == 0)) {
                removed = true;
                continue;
            }
            csilk_json_t* cp = csilk_json_copy(v);
            if (cp) {
                csilk_json_add_object(next, k, cp);
            }
        }
        csilk_json_free(doc);
        size_t slen = 0;
        char*  s = csilk_json_serialize_pretty(next, &slen);
        csilk_json_free(next);
        if (removed && s) {
            (void)write_output_file_atomic(cfg_path, s);
        }
        free(s);
        printf(removed ? "Unset %s in %s\n" : "Key '%s' was not set in %s\n", key, cfg_path);
        return 0;
    }

    if (strcmp(sub, "rules") == 0) {
        const char* rsub = (argc > 1 && argv[1][0] != '-') ? argv[1] : "list";
        if (strcmp(rsub, "add") == 0) {
            if (argc < 4) {
                fprintf(stderr, "Usage: pico-agent config rules add <allow|prompt|forbid> <prefix> [--workspace] [-C <dir>]\n");
                return 1;
            }
            const char* act_s = argv[2];
            const char* prefix = argv[3];
            ai_exec_rule_action_t act = AI_EXEC_RULE_NONE;
            if (strcasecmp(act_s, "allow") == 0) act = AI_EXEC_RULE_ALLOW;
            else if (strcasecmp(act_s, "prompt") == 0) act = AI_EXEC_RULE_PROMPT;
            else if (strcasecmp(act_s, "forbid") == 0 || strcasecmp(act_s, "deny") == 0) act = AI_EXEC_RULE_FORBID;
            if (act == AI_EXEC_RULE_NONE) {
                fprintf(stderr, "Error: invalid rule action '%s' (expected allow|prompt|forbid)\n", act_s);
                return 1;
            }
            bool        use_ws = false;
            const char* cwd = ".";
            for (int i = 4; i < argc; i++) {
                if (strcmp(argv[i], "--workspace") == 0) use_ws = true;
                else if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) cwd = argv[++i];
            }
            char err_buf[256] = {0};
            if (pico_coding_config_persist_exec_rule(prefix, act, use_ws, cwd, err_buf, sizeof(err_buf)) != 0) {
                fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to add rule");
                return 1;
            }
            printf("Added exec_policy rule: %s %s\n", act_s, prefix);
            return 0;
        }
        if (strcmp(rsub, "remove") == 0 || strcmp(rsub, "rm") == 0) {
            if (argc < 3) {
                fprintf(stderr, "Usage: pico-agent config rules remove <prefix> [--workspace] [-C <dir>]\n");
                return 1;
            }
            const char* prefix = argv[2];
            bool        use_ws = false;
            const char* cwd = ".";
            for (int i = 3; i < argc; i++) {
                if (strcmp(argv[i], "--workspace") == 0) use_ws = true;
                else if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) cwd = argv[++i];
            }
            char err_buf[256] = {0};
            if (pico_coding_config_remove_exec_rule(prefix, use_ws, cwd, err_buf, sizeof(err_buf)) != 0) {
                fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to remove rule");
                return 1;
            }
            printf("Removed exec_policy rule: %s\n", prefix);
            return 0;
        }
        const char* cwd = ".";
        for (int i = (strcmp(rsub, "list") == 0 ? 2 : 1); i < argc; i++) {
            if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        pico_coding_config_t cfg;
        pico_coding_config_load(ws_real, NULL, &cfg);
        if (cfg.exec_rule_count == 0) {
            printf("No exec_policy rules configured.\n");
            return 0;
        }
        for (size_t i = 0; i < cfg.exec_rule_count; i++) {
            const char* a = cfg.exec_rules[i].action == AI_EXEC_RULE_ALLOW ? "allow" :
                            (cfg.exec_rules[i].action == AI_EXEC_RULE_FORBID ? "forbid" : "prompt");
            printf("%-8s %s\n", a, cfg.exec_rules[i].prefix);
        }
        return 0;
    }

    if (strcmp(sub, "set") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: pico-agent config set <key> <value> [--workspace] [-C <dir>]\n");
            return 1;
        }
        const char* key = argv[1];
        const char* val = argv[2];
        const char* cwd = ".";
        bool        use_ws = false;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--workspace") == 0) {
                use_ws = true;
            } else if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) &&
                       i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        pico_coding_config_t tmp;
        memset(&tmp, 0, sizeof(tmp));
        char kv[640];
        snprintf(kv, sizeof(kv), "%s=%s", key, val);
        if (pico_coding_config_apply_override(&tmp, kv) != 0) {
            fprintf(stderr, "Error: invalid config key/value: %s=%s\n", key, val);
            return 1;
        }

        char base_dir[PATH_MAX + 32];
        if (use_ws) {
            char ws_real[PATH_MAX];
            if (!realpath(cwd, ws_real)) {
                fprintf(stderr, "Error: workspace directory does not exist: %s\n", cwd);
                return 1;
            }
            snprintf(base_dir, sizeof(base_dir), "%s/.pico-agent", ws_real);
        } else {
            if (!get_pico_home_cli(base_dir, sizeof(base_dir))) {
                fprintf(stderr, "Error: cannot resolve PICO_AGENT_HOME\n");
                return 1;
            }
        }
        if (ensure_dir_cli(base_dir) != 0) {
            fprintf(stderr, "Error: failed to create %s\n", base_dir);
            return 1;
        }
        char cfg_path[PATH_MAX + 64];
        snprintf(cfg_path, sizeof(cfg_path), "%s/config.json", base_dir);

        char*         raw = read_file_text_simple(cfg_path);
        csilk_json_t* doc = raw ? csilk_json_parse(raw) : NULL;
        free(raw);
        if (!doc || !csilk_json_is_object(doc)) {
            csilk_json_free(doc);
            doc = csilk_json_object();
        }
        csilk_json_t* next = csilk_json_object();
        size_t        n = csilk_json_object_size(doc);
        for (size_t i = 0; i < n; i++) {
            const char*         k = csilk_json_object_key(doc, i);
            const csilk_json_t* v = csilk_json_object_val(doc, i);
            if (!k || !v || strcmp(k, key) == 0) {
                continue;
            }
            csilk_json_t* cp = csilk_json_copy(v);
            if (cp) {
                csilk_json_add_object(next, k, cp);
            }
        }
        csilk_json_free(doc);

        if (strcmp(key, "max_turns") == 0 || strcmp(key, "context_window") == 0 ||
            strcmp(key, "auto_compact_pct") == 0 || strcmp(key, "project_doc_max_bytes") == 0) {
            csilk_json_add_int(next, key, atoi(val));
        } else if (strcmp(key, "web_search") == 0 || strcmp(key, "bell") == 0 ||
                   strcmp(key, "thinking") == 0 || strcmp(key, "enable_thinking") == 0 ||
                   strcmp(key, "tui_mouse_scroll") == 0 ||
                   strcmp(key, "sandbox_network_access") == 0 ||
                   strcmp(key, "sandbox_workspace_write.network_access") == 0) {
            bool bv = (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 ||
                       strcasecmp(val, "on") == 0);
            const char* store_key = (strcmp(key, "sandbox_workspace_write.network_access") == 0)
                                        ? "sandbox_network_access"
                                        : key;
            csilk_json_add_bool(next, store_key, bv);
        } else if (strcmp(key, "history.persistence") == 0) {
            csilk_json_add_string(next, "history_persistence", val);
        } else if (strcmp(key, "env_policy") == 0 || strcmp(key, "shell_environment_policy") == 0) {
            csilk_json_t* ep = csilk_json_object();
            csilk_json_add_string(ep, "inherit", ai_env_policy_mode_to_string(tmp.env_policy.mode));
            csilk_json_add_object(next, "shell_environment_policy", ep);
        } else {
            csilk_json_add_string(next, key, val);
        }

        size_t slen = 0;
        char*  s = csilk_json_serialize_pretty(next, &slen);
        csilk_json_free(next);
        if (!s) {
            return 1;
        }
        int wrc = write_output_file_atomic(cfg_path, s);
        free(s);
        if (wrc != 0) {
            fprintf(stderr, "Error: failed to write %s\n", cfg_path);
            return 1;
        }
        printf("Updated %s: %s = %s\n", cfg_path, key, val);
        return 0;
    }

    const char* cwd = ".";
    const char* profile = NULL;
    bool        as_json = false;
    for (int i = arg_i; i < argc; i++) {
        if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
            cwd = argv[++i];
        } else if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--profile") == 0) &&
                   i + 1 < argc) {
            profile = argv[++i];
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = true;
        }
    }
    char ws_real[PATH_MAX];
    if (!realpath(cwd, ws_real)) {
        snprintf(ws_real, sizeof(ws_real), "%s", cwd);
    }

    if (strcmp(sub, "profiles") == 0) {
        char   paths[2][PATH_MAX + 64];
        size_t pc = 0;
        char   home_dir[PATH_MAX];
        if (get_pico_home_cli(home_dir, sizeof(home_dir))) {
            snprintf(paths[pc++], sizeof(paths[0]), "%s/config.json", home_dir);
        }
        snprintf(paths[pc++], sizeof(paths[0]), "%s/.pico-agent/config.json", ws_real);
        bool any = false;
        for (size_t pi = 0; pi < pc; pi++) {
            char*         raw = read_file_text_simple(paths[pi]);
            csilk_json_t* doc = raw ? csilk_json_parse(raw) : NULL;
            free(raw);
            const csilk_json_t* profs = doc ? csilk_json_get_object(doc, "profiles") : NULL;
            if (profs && csilk_json_is_object(profs)) {
                size_t n = csilk_json_object_size(profs);
                for (size_t i = 0; i < n; i++) {
                    const char* k = csilk_json_object_key(profs, i);
                    if (k) {
                        printf("%s\n", k);
                        any = true;
                    }
                }
            }
            csilk_json_free(doc);
        }
        if (!any) {
            printf("No profiles defined.\n");
        }
        return 0;
    }

    pico_coding_config_t cfg;
    pico_coding_config_load(ws_real, profile, &cfg);
    char                           inst_paths[34][PATH_MAX];
    size_t                         inst_cnt = coding_discover_instruction_files(ws_real, inst_paths, 34);
    coding_skill_meta_t            skills[64];
    size_t                         skill_cnt = coding_skills_discover(ws_real, skills, 64);
    coding_local_mcp_server_info_t mcps[32];
    size_t                         mcp_cnt = coding_local_mcp_list_servers(ws_real, mcps, 32);

    if (as_json) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "workspace", ws_real);
        csilk_json_add_string(o, "profile", cfg.profile);
        csilk_json_add_string(o, "provider", cfg.provider);
        csilk_json_add_string(o, "model", cfg.model);
        csilk_json_add_string(o, "reasoning_effort", cfg.reasoning_effort);
        csilk_json_add_string(o, "sandbox_mode", ai_sandbox_mode_to_string(cfg.has_sandbox ? cfg.sandbox : AI_SANDBOX_WORKSPACE_WRITE));
        csilk_json_add_string(o, "approval_policy", ai_approval_policy_to_string(cfg.has_approval ? cfg.approval : AI_APPROVAL_ON_REQUEST));
        csilk_json_add_bool(o, "web_search", cfg.has_web_search ? cfg.web_search : false);
        csilk_json_add_int(o, "auto_compact_pct", cfg.auto_compact_pct == 0 ? 80 : (cfg.auto_compact_pct < 0 ? 0 : cfg.auto_compact_pct));
        csilk_json_add_bool(o, "bell", cfg.has_bell ? cfg.bell : false);
        csilk_json_add_bool(o, "tui_mouse_scroll", cfg.tui_mouse_scroll);
        csilk_json_add_bool(o, "sandbox_network_access",
                            cfg.has_sandbox_network ? cfg.sandbox_network_access : false);
        csilk_json_add_int(o, "project_doc_max_bytes",
                           cfg.project_doc_max_bytes > 0 ? cfg.project_doc_max_bytes : 32768);
        csilk_json_add_string(o, "model_verbosity",
                              cfg.model_verbosity[0] ? cfg.model_verbosity : "default");
        csilk_json_add_string(o, "history_persistence",
                              cfg.history_disabled ? "none" : "save-all");
        csilk_json_add_string(o, "notify", cfg.notify_cmd);
        csilk_json_add_string(o, "env_policy", ai_env_policy_mode_to_string(cfg.env_policy.mode));
        csilk_json_add_int(o, "max_turns", cfg.max_turns > 0 ? cfg.max_turns : AI_CODING_DEFAULT_MAX_TURNS);
        csilk_json_add_int(o, "context_window", cfg.context_window > 0 ? cfg.context_window : 128000);
        csilk_json_add_int(o, "exec_policy_rules", (int64_t)cfg.exec_rule_count);
        csilk_json_add_string(o, "trust_level", cfg.workspace_trust_level[0] ? cfg.workspace_trust_level : "unset");
        csilk_json_add_int(o, "instruction_files", (int64_t)inst_cnt);
        csilk_json_add_int(o, "skills", (int64_t)skill_cnt);
        csilk_json_add_int(o, "mcp_servers", (int64_t)mcp_cnt);
        char* s = csilk_json_serialize_pretty(o, NULL);
        csilk_json_free(o);
        if (s) {
            printf("%s\n", s);
            free(s);
        }
        return 0;
    }

    printf("Effective config (%s):\n", ws_real);
    printf("  profile:           %s\n", cfg.profile[0] ? cfg.profile : "(default)");
    printf("  provider/model:    %s / %s\n",
           cfg.provider[0] ? cfg.provider : "(default)",
           cfg.model[0] ? cfg.model : "(default)");
    printf("  reasoning_effort:  %s\n", cfg.reasoning_effort[0] ? cfg.reasoning_effort : "auto");
    printf("  sandbox_mode:      %s\n",
           ai_sandbox_mode_to_string(cfg.has_sandbox ? cfg.sandbox : AI_SANDBOX_WORKSPACE_WRITE));
    printf("  approval_policy:   %s\n",
           ai_approval_policy_to_string(cfg.has_approval ? cfg.approval : AI_APPROVAL_ON_REQUEST));
    printf("  web_search:        %s\n", (cfg.has_web_search && cfg.web_search) ? "on" : "off");
    printf("  auto_compact_pct:  %d\n",
           cfg.auto_compact_pct == 0 ? 80 : (cfg.auto_compact_pct < 0 ? 0 : cfg.auto_compact_pct));
    printf("  bell:              %s\n", (cfg.has_bell && cfg.bell) ? "on" : "off");
    printf("  tui_mouse_scroll:  %s\n", cfg.tui_mouse_scroll ? "on" : "off");
    printf("  sandbox_net:       %s\n", (cfg.has_sandbox_network && cfg.sandbox_network_access) ? "allow" : "blocked");
    printf("  doc_max_bytes:     %d\n", cfg.project_doc_max_bytes > 0 ? cfg.project_doc_max_bytes : 32768);
    printf("  model_verbosity:   %s\n", cfg.model_verbosity[0] ? cfg.model_verbosity : "default");
    printf("  history:           %s\n", cfg.history_disabled ? "none" : "save-all");
    printf("  notify:            %s\n", cfg.notify_cmd[0] ? cfg.notify_cmd : "(none)");
    printf("  env_policy:        %s\n", ai_env_policy_mode_to_string(cfg.env_policy.mode));
    printf("  max_turns:         %d\n", cfg.max_turns > 0 ? cfg.max_turns : AI_CODING_DEFAULT_MAX_TURNS);
    printf("  context_window:    %d\n", cfg.context_window > 0 ? cfg.context_window : 128000);
    printf("  exec_policy_rules: %zu\n", cfg.exec_rule_count);
    printf("  trust_level:       %s\n", cfg.workspace_trust_level[0] ? cfg.workspace_trust_level : "unset");
    printf("  instruction_files: %zu\n", inst_cnt);
    printf("  skills:            %zu\n", skill_cnt);
    printf("  mcp_servers:       %zu\n", mcp_cnt);
    return 0;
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
               "    COMPREPLY=( $(compgen -W \"serve exec cli resume fork sessions review mcp sandbox config completion apply mcp-server execpolicy login logout auth features doctor agents app-server runner\" -- \"${cur}\") )\n"
               "  elif [[ ${COMP_CWORD} -eq 2 ]]; then\n"
               "    case \"${sub}\" in\n"
               "      sessions) COMPREPLY=( $(compgen -W \"list search show rename delete export prune\" -- \"${cur}\") ) ;;\n"
               "      mcp) COMPREPLY=( $(compgen -W \"list add get enable disable remove test tools resources read-resource\" -- \"${cur}\") ) ;;\n"
               "      config) COMPREPLY=( $(compgen -W \"show get set unset trust untrust rules profiles\" -- \"${cur}\") ) ;;\n"
               "      execpolicy) COMPREPLY=( $(compgen -W \"check validate test\" -- \"${cur}\") ) ;;\n"
               "      features) COMPREPLY=( $(compgen -W \"list enable disable\" -- \"${cur}\") ) ;;\n"
               "      agents) COMPREPLY=( $(compgen -W \"list show create\" -- \"${cur}\") ) ;;\n"
               "      auth) COMPREPLY=( $(compgen -W \"status\" -- \"${cur}\") ) ;;\n"
               "      exec) COMPREPLY=( $(compgen -W \"resume --full-auto --auto --search --experimental-json --output-schema -o -C -m\" -- \"${cur}\") ) ;;\n"
               "      completion) COMPREPLY=( $(compgen -W \"bash zsh fish\" -- \"${cur}\") ) ;;\n"
               "      *) COMPREPLY=( $(compgen -W \"-C --cwd --add-dir -s --sandbox -a --approval --full-auto --auto --yolo --plan -m --model --provider --effort -p --profile -c --config --search --image --output-last-message --output-schema --color --skip-git-repo-check --title --check --dry-run --stat --env --header --bearer-env --with-api-key --base-url --rule --rules --rules-file --allow-network --ephemeral --json --experimental-json --codex-events --thinking --plain --version --help\" -- \"${cur}\") ) ;;\n"
               "    esac\n"
               "  else\n"
               "    COMPREPLY=( $(compgen -W \"-C --cwd --add-dir -s --sandbox -a --approval --full-auto --auto --yolo --plan -m --model --provider --effort -p --profile -c --config --search --image --output-last-message --output-schema --color --skip-git-repo-check --title --check --dry-run --stat --days --keep --all --env --header --bearer-env --with-api-key --base-url --rule --rules --rules-file --allow-network --ephemeral --json --experimental-json --codex-events --thinking --plain --version --help\" -- \"${cur}\") )\n"
               "  fi\n"
               "}\n"
               "complete -F _pico_agent_completions pico-agent\n");
        return 0;
    }
    if (strcmp(sh, "zsh") == 0) {
        printf("#compdef pico-agent\n"
               "_pico_agent() {\n"
               "  local -a cmds=(serve exec cli resume fork sessions review mcp sandbox config completion apply mcp-server execpolicy login logout auth features doctor agents app-server runner)\n"
               "  local -a flags=(-C --cwd --add-dir -s --sandbox -a --approval --full-auto --auto --yolo --plan -m --model --provider --effort -p --profile -c --config --search --image --output-last-message --output-schema --color --skip-git-repo-check --title --check --dry-run --stat --days --keep --all --env --header --bearer-env --with-api-key --base-url --rule --rules --rules-file --allow-network --ephemeral --json --experimental-json --codex-events --thinking --plain --version --help)\n"
               "  if (( CURRENT == 2 )); then\n"
               "    _describe 'command' cmds\n"
               "  elif (( CURRENT == 3 )); then\n"
               "    case \"${words[2]}\" in\n"
               "      sessions) local -a sub=(list search show rename delete export prune); _describe 'subcommand' sub ;;\n"
               "      mcp) local -a sub=(list add get enable disable remove test tools resources read-resource); _describe 'subcommand' sub ;;\n"
               "      config) local -a sub=(show get set unset trust untrust rules profiles); _describe 'subcommand' sub ;;\n"
               "      execpolicy) local -a sub=(check validate test); _describe 'subcommand' sub ;;\n"
               "      features) local -a sub=(list enable disable); _describe 'subcommand' sub ;;\n"
               "      agents) local -a sub=(list show create); _describe 'subcommand' sub ;;\n"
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
        printf("set -l cmds serve exec cli resume fork sessions review mcp sandbox config completion apply mcp-server execpolicy login logout auth features doctor agents app-server runner\n"
               "complete -c pico-agent -n \"not __fish_seen_subcommand_from $cmds\" -a \"$cmds\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from sessions\" -a \"list search show rename delete export prune\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from mcp\" -a \"list add get enable disable remove test tools resources read-resource\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from config\" -a \"show get set unset trust untrust rules profiles\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from execpolicy\" -a \"check validate test\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from features\" -a \"list enable disable\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from agents\" -a \"list show create\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from auth\" -a \"status\"\n"
               "complete -c pico-agent -n \"__fish_seen_subcommand_from exec\" -a \"resume\"\n"
               "complete -c pico-agent -l cwd -s C -d 'Workspace directory'\n"
               "complete -c pico-agent -l sandbox -s s -a 'read-only workspace-write danger-full-access'\n"
               "complete -c pico-agent -l approval -s a -a 'untrusted on-request on-failure never'\n"
               "complete -c pico-agent -l model -s m -d 'Override model'\n"
               "complete -c pico-agent -l search -d 'Enable web_search tools'\n"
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
        patch_text = read_stdin_all();
    } else {
        patch_text = read_file_text_simple(patch_file);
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
            if (get_pico_home_cli(ph, sizeof(ph))) {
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
    pico_coding_config_load(cwd, NULL, &cfg);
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
pico_cli_run_auth(int argc, char** argv)
{
    bool json_out = false;
    const char* sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "status";
    int start = (argc > 0 && argv[0][0] != '-') ? 1 : 0;
    for (int i = start; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json_out = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: pico-agent auth status [--json]\n");
            return 0;
        }
    }
    if (strcmp(sub, "status") != 0) {
        fprintf(stderr, "Error: unknown auth subcommand '%s' (expected 'status')\n", sub);
        return 1;
    }
    char* s = pico_coding_auth_status_json();
    if (!s) {
        fprintf(stderr, "Error: failed to read auth status\n");
        return 1;
    }
    if (json_out) {
        printf("%s\n", s);
        free(s);
        return 0;
    }
    csilk_json_t* doc = csilk_json_parse(s);
    free(s);
    if (!doc) {
        return 1;
    }
    bool env_set = csilk_json_as_bool(csilk_json_get(doc, "env_api_key_set"), false);
    const char* def_p = csilk_json_get_string(doc, "default_provider");
    const char* af = csilk_json_get_string(doc, "auth_file");
    printf("Auth file:        %s\n", af ? af : "(unset)");
    printf("Env API key set:  %s\n", env_set ? "yes" : "no");
    printf("Default provider: %s\n", (def_p && def_p[0]) ? def_p : "(none)");
    const csilk_json_t* provs = csilk_json_get_array(doc, "providers");
    size_t n = provs ? csilk_json_array_size(provs) : 0;
    if (n == 0) {
        printf("Stored credentials: (none)\n");
    } else {
        printf("Stored credentials (%zu):\n", n);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* it = csilk_json_array_get(provs, i);
            const char*         pn = it ? csilk_json_get_string(it, "provider") : "";
            const char*         kp = it ? csilk_json_get_string(it, "key_preview") : "";
            const char*         bu = it ? csilk_json_get_string(it, "base_url") : "";
            const char*         md = it ? csilk_json_get_string(it, "model") : "";
            printf("  - %s  key=%s%s%s%s%s\n",
                   pn ? pn : "",
                   kp ? kp : "",
                   (bu && bu[0]) ? "  base_url=" : "",
                   (bu && bu[0]) ? bu : "",
                   (md && md[0]) ? "  model=" : "",
                   (md && md[0]) ? md : "");
        }
    }
    csilk_json_free(doc);
    return 0;
}

int
pico_cli_run_login(int argc, char** argv)
{
    if (argc > 0 && strcmp(argv[0], "status") == 0) {
        return pico_cli_run_auth(argc, argv);
    }
    bool        with_key_stdin = false;
    const char* provider = "openai";
    const char* base_url = NULL;
    const char* model = NULL;
    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage: pico-agent login [--with-api-key] [--provider <id>] [--base-url <url>] [--model <model>]\n");
            printf("       pico-agent login status [--json]\n");
            return 0;
        } else if (strcmp(a, "--with-api-key") == 0) {
            with_key_stdin = true;
        } else if (strcmp(a, "--provider") == 0 && i + 1 < argc) {
            provider = argv[++i];
        } else if (strcmp(a, "--base-url") == 0 && i + 1 < argc) {
            base_url = argv[++i];
        } else if ((strcmp(a, "--model") == 0 || strcmp(a, "-m") == 0) && i + 1 < argc) {
            model = argv[++i];
        } else {
            fprintf(stderr, "Error: unknown login option '%s'\n", a);
            return 1;
        }
    }

    char key_buf[512] = {0};
    if (with_key_stdin) {
        if (!fgets(key_buf, sizeof(key_buf), stdin)) {
            fprintf(stderr, "Error: failed to read API key from stdin\n");
            return 1;
        }
    } else {
        FILE* tty = fopen("/dev/tty", "r");
        FILE* tty_out = fopen("/dev/tty", "w");
        if (!tty || !tty_out) {
            if (tty) fclose(tty);
            if (tty_out) fclose(tty_out);
            fprintf(stderr, "Error: no interactive TTY; pass --with-api-key to read key from stdin\n");
            return 1;
        }
        struct termios oldt, newt;
        bool           changed = false;
        if (tcgetattr(fileno(tty), &oldt) == 0) {
            newt = oldt;
            newt.c_lflag &= ~(tcflag_t)ECHO;
            changed = (tcsetattr(fileno(tty), TCSANOW, &newt) == 0);
        }
        fprintf(tty_out, "API key for provider '%s': ", provider);
        fflush(tty_out);
        bool got = (fgets(key_buf, sizeof(key_buf), tty) != NULL);
        if (changed) {
            (void)tcsetattr(fileno(tty), TCSANOW, &oldt);
        }
        fprintf(tty_out, "\n");
        fflush(tty_out);
        fclose(tty);
        fclose(tty_out);
        if (!got) {
            fprintf(stderr, "Error: aborted\n");
            return 1;
        }
    }

    size_t len = strlen(key_buf);
    while (len > 0 && (key_buf[len - 1] == '\n' || key_buf[len - 1] == '\r' ||
                       key_buf[len - 1] == ' ' || key_buf[len - 1] == '\t')) {
        key_buf[--len] = '\0';
    }
    if (len == 0) {
        fprintf(stderr, "Error: API key must not be empty\n");
        return 1;
    }

    char err_buf[256] = {0};
    int  rc = pico_coding_auth_save(provider, key_buf, base_url, model, err_buf, sizeof(err_buf));
    char masked[64] = {0};
    if (len <= 8) {
        snprintf(masked, sizeof(masked), "****");
    } else {
        snprintf(masked, sizeof(masked), "%.3s...%s", key_buf, key_buf + len - 4);
    }
    explicit_bzero(key_buf, sizeof(key_buf));
    if (rc != 0) {
        fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to save credentials");
        return 1;
    }
    printf("Logged in for provider '%s' (%s)\n", provider, masked);
    return 0;
}

int
pico_cli_run_logout(int argc, char** argv)
{
    const char* provider = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: pico-agent logout [--provider <id>]\n");
            return 0;
        } else if (strcmp(argv[i], "--provider") == 0 && i + 1 < argc) {
            provider = argv[++i];
        } else {
            fprintf(stderr, "Error: unknown logout option '%s'\n", argv[i]);
            return 1;
        }
    }
    char err_buf[256] = {0};
    if (pico_coding_auth_remove(provider, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "logout failed");
        return 1;
    }
    if (provider && provider[0]) {
        printf("Removed credentials for provider '%s'\n", provider);
    } else {
        printf("Logged out (cleared stored credentials)\n");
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
                   "Features: web_search, hooks, mcp_pool, auto_compact, bell, thinking, subagents\n");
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
        csilk_json_add_bool(o, "landlock_available", landlock_ok);
        csilk_json_add_number(o, "landlock_abi", (double)landlock_abi);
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
        printf("  sandbox:       %s (backend=%s, bwrap=%s, unshare_pid=%s, landlock=%s/abi=%d)\n",
               ai_sandbox_mode_to_string(sb),
               sb_backend,
               bwrap_ok ? "yes" : "no",
               bwrap_pid ? "yes" : "no",
               landlock_ok ? "yes" : "no",
               landlock_abi);
        printf("  approval:      %s (trust=%s)\n",
               ai_approval_policy_to_string(ap),
               cfg.workspace_trust_level);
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
