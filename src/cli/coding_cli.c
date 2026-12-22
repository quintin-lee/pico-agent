#include "cli/coding_cli.h"
#include "cli/coding_config.h"
#include "cli/coding_session.h"
#include "cli/coding_tui.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/coding_bg_proc.h"
#include "services/ai/coding/coding_context.h"
#include "services/ai/coding/coding_local_mcp.h"
#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/coding/coding_skills.h"
#include "services/ai/coding/coding_types.h"
#include "services/ai/policy/permission.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/registry.h"

#include <curl/curl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
        } else if (file_readable("config/ai.json")) {
            snprintf(resolved_cfg, sizeof(resolved_cfg), "config/ai.json");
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
        const char* env_endpoint = getenv("AI_API_ENDPOINT");
        if (!env_endpoint || !env_endpoint[0]) {
            env_endpoint = getenv("OPENAI_BASE_URL");
        }
        const char* env_model = getenv("AI_MODEL");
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
    coding_bg_proc_stop_all();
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
    bool                 fork_session;
    bool                 ephemeral;
    int                  max_turns;
    bool                 has_max_turns;
    bool                 json_output;
    bool                 enable_thinking;
    bool                 has_thinking;
    bool                 plain;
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
           "  --max-turns <n>        Max agent iterations (default: 40)\n"
           "  --config <path>        Path to ai.json config file\n"
           "  --ephemeral            Do not persist session to disk\n"
           "  -o, --output-last-message <file>\n"
           "                         Write final assistant message to file\n"
           "  --output-schema <file> Validate final response against JSON output requirement\n"
           "  --thinking             Enable reasoning/thinking output\n"
           "  --json                 Emit NDJSON events on stdout\n"
           "  --help                 Show this help message\n"
           "Tips: Use @path to attach files and $skill-name to invoke local SKILL.md.\n");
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
           "  --max-turns <n>        Max agent iterations (default: 40)\n"
           "  --config <path>        Path to ai.json config file\n"
           "  --thinking             Enable reasoning/thinking output\n"
           "  --continue, -c         Resume latest session for this workspace\n"
           "  --resume <id>          Resume a specific session by ID or prefix\n"
           "  --ephemeral            Do not persist session to disk\n"
           "  --plain                Use line-oriented REPL instead of full-screen TUI\n"
           "  --help                 Show this help message\n"
           "Commands:\n"
           "  /help /mode /cwd /sandbox /approval /model /provider /effort /thinking\n"
           "  /diff /undo /compact /status /sessions /resume /fork /skills /mcp\n"
           "  /export /copy /init /clear /exit\n"
           "  !<cmd>                 Run shell command directly in workspace\n"
           "  @path / $skill         Attach file or local skill into prompt context\n");
}

static int
parse_cli_opts(int argc, char** argv, cli_opts_t* opts, bool allow_positional)
{
    memset(opts, 0, sizeof(*opts));
    opts->cwd = ".";
    opts->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    opts->approval = AI_APPROVAL_ON_REQUEST;
    opts->max_turns = 40;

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
            if (mt > 0 && mt <= 200) {
                opts->max_turns = mt;
                opts->has_max_turns = true;
            }
        } else if (strcmp(a, "--json") == 0) {
            opts->json_output = true;
        } else if (strcmp(a, "--thinking") == 0) {
            opts->enable_thinking = true;
            opts->has_thinking = true;
        } else if (strcmp(a, "--plain") == 0) {
            opts->plain = true;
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
    for (size_t i = 0;
         i < out_cfg->extra_writable_dir_count &&
         opts->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS;
         i++) {
        opts->extra_writable_dirs[opts->extra_writable_dir_count++] = out_cfg->extra_writable_dirs[i];
    }
}

typedef struct {
    bool               json_output;
    bool               interactive_tty;
    bool               had_patch_success;
    const char*        workspace_root;
    pico_undo_stack_t* undo_stack;
    ai_runtime_stats_t last_stats;
    char*              accumulated;
    size_t             acc_len;
    size_t             acc_cap;
} cli_stream_state_t;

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
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "content", chunk ? chunk : "");
        emit_ndjson_event("delta", o);
    } else {
        fputs(chunk ? chunk : "", stdout);
        fflush(stdout);
    }
}

static void
cli_on_thinking_chunk(const char* chunk, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->json_output) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "content", chunk ? chunk : "");
        emit_ndjson_event("thinking", o);
    } else {
        fprintf(stderr, "%s", chunk ? chunk : "");
        fflush(stderr);
    }
}

static void
cli_on_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->undo_stack && st->workspace_root && name && strcmp(name, "apply_patch") == 0 &&
        args_json && args_json[0]) {
        csilk_json_t* a = csilk_json_parse(args_json);
        if (a && csilk_json_is_object(a)) {
            const char* path = csilk_json_get_string(a, "path");
            if (path && path[0]) {
                pico_undo_snapshot_file(st->undo_stack, st->workspace_root, path);
            }
        }
        csilk_json_free(a);
    }

    if (st->json_output) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "id", id ? id : "");
        csilk_json_add_string(o, "name", name ? name : "");
        csilk_json_add_string(o, "arguments", args_json ? args_json : "");
        emit_ndjson_event("tool_call", o);
    } else {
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
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "call_id", call_id ? call_id : "");
        csilk_json_add_string(o, "stream", stream ? stream : "stdout");
        csilk_json_add_string(o, "chunk", chunk ? chunk : "");
        emit_ndjson_event("tool_output", o);
    } else if (chunk && chunk[0]) {
        fputs(chunk, stderr);
        fflush(stderr);
    }
}

static void
cli_on_file_diff(const char* call_id, const char* path, const char* diff_text, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->json_output) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "call_id", call_id ? call_id : "");
        csilk_json_add_string(o, "path", path ? path : "");
        csilk_json_add_string(o, "diff", diff_text ? diff_text : "");
        emit_ndjson_event("tool_diff", o);
    } else if (diff_text && diff_text[0]) {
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
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "call_id", call_id ? call_id : "");
        csilk_json_t* parsed = csilk_json_parse(plan_json);
        if (parsed) {
            csilk_json_add_object(o, "plan", parsed);
        } else {
            csilk_json_add_string(o, "plan", plan_json);
        }
        emit_ndjson_event("plan_update", o);
    } else {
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
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "id", id ? id : "");
        csilk_json_add_string(o, "name", name ? name : "");
        csilk_json_add_string(o, "result", result_json ? result_json : "");
        emit_ndjson_event("tool_result", o);
    } else {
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
cli_on_error(const ai_runtime_status_t* status, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    const char* msg = (status && status->detail[0])
                          ? status->detail
                          : ((status && status->message[0]) ? status->message : "error");
    if (st->json_output) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_number(o, "code", status ? (double)status->code : -1);
        csilk_json_add_string(o, "message", msg);
        emit_ndjson_event("error", o);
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
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "finish_reason", stats ? stats->finish_reason : "stop");
        csilk_json_add_number(o, "iterations", stats ? (double)stats->iterations_done : 0);
        csilk_json_add_number(o, "tool_calls", stats ? (double)stats->tool_calls_count : 0);
        csilk_json_add_number(o, "total_tokens", stats ? (double)stats->total_tokens : 0);
        csilk_json_add_number(o, "elapsed_ms", stats ? (double)stats->elapsed_ms : 0);
        emit_ndjson_event("done", o);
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
    char  attached[512] = {0};
    char* expanded_prompt =
        pico_cli_expand_at_mentions(workspace_root, prompt, attached, sizeof(attached));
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
        pico_undo_begin_turn(undo_stack, csilk_json_array_size(history));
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
        .interactive_tty = interactive_tty,
        .had_patch_success = false,
        .workspace_root = workspace_root,
        .undo_stack = undo_stack,
        .accumulated = NULL,
        .acc_len = 0,
        .acc_cap = 0,
    };
    memset(&st.last_stats, 0, sizeof(st.last_stats));

    ai_runtime_callbacks_t cbs = {
        .on_text_chunk = cli_on_text_chunk,
        .on_thinking_chunk = cli_on_thinking_chunk,
        .on_tool_call = cli_on_tool_call,
        .on_tool_result = cli_on_tool_result,
        .on_error = cli_on_error,
        .on_done = cli_on_done,
        .on_tool_output_chunk = cli_on_tool_output_chunk,
        .on_approval_request = cli_on_approval_request,
        .on_file_diff = cli_on_file_diff,
        .on_plan_update = cli_on_plan_update,
    };

    g_cli_cancel = false;
    g_cli_in_turn = true;
    ai_runtime_status_t status = ai_runtime_execute_stream(NULL, &rctx, &cbs, &st);
    g_cli_in_turn = false;

    if (undo_stack) {
        if (st.had_patch_success) {
            pico_undo_commit_turn(undo_stack);
        } else {
            pico_undo_discard_turn(undo_stack);
        }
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
        opts.max_turns = 40;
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
            } else if (strcmp(a, "--thinking") == 0) {
                opts.enable_thinking = true;
                opts.has_thinking = true;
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

    bool               has_tty = (access("/dev/tty", R_OK | W_OK) == 0);
    ai_runtime_stats_t stats;
    memset(&stats, 0, sizeof(stats));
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
                               opts.json_output,
                               &cache,
                               NULL,
                               &history,
                               prompt,
                               has_tty && !opts.json_output,
                               &stats,
                               &last_msg);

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

    if (opts.output_last_message && opts.output_last_message[0] && last_msg) {
        if (write_output_file_atomic(opts.output_last_message, last_msg) != 0) {
            fprintf(stderr, "Error: failed to write --output-last-message: %s\n", opts.output_last_message);
            rc = 1;
        }
    }
    if (rc == 0 && parsed_output_schema) {
        char verr[256] = {0};
        if (!pico_cli_validate_json_schema(last_msg, parsed_output_schema, verr, sizeof(verr))) {
            fprintf(stderr,
                    "Error: final output failed --output-schema validation: %s\n",
                    verr[0] ? verr : "schema mismatch");
            rc = 1;
        }
    }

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
            .resume_session_id = opts->resume_id,
            .continue_latest = opts->continue_latest,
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
    printf("  commands:  /help /mode /cwd /sandbox /approval /model /effort /diff /undo /compact /status /sessions /resume /fork /skills /mcp /export /init /clear /exit\n\n");

    char warn_buf[256] = {0};
    if (!pico_cli_check_provider_ready(
            cur_provider, NULL, 0, NULL, 0, warn_buf, sizeof(warn_buf)) &&
        warn_buf[0]) {
        fprintf(stderr, "WARN: %s\n", warn_buf);
    }

    if (opts->prompt && opts->prompt[0]) {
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
            ai_approval_session_cache_clear(&cache);
            pico_undo_stack_clear(&undo_stack);
            pico_cli_session_generate_id(session_id, sizeof(session_id));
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
            size_t before = pico_cli_estimate_history_tokens(history);
            bool   used_llm = false;
            pico_cli_compact_history(&history,
                                     strncmp(line, "/compact ", 9) == 0 ? line + 9 : NULL,
                                     cur_provider,
                                     cur_model,
                                     true,
                                     &used_llm);
            size_t after = pico_cli_estimate_history_tokens(history);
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
            printf("Compacted history%s (~%zu -> ~%zu est. tokens).\n",
                   used_llm ? " (LLM)" : " (heuristic)",
                   before,
                   after);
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
                            false,
                            &cache,
                            &undo_stack,
                            &history,
                            line,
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
    }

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
    opts.max_turns = 40;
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
        opts.continue_latest = true;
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
pico_cli_run_review(int argc, char** argv)
{
    cli_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.cwd = ".";
    opts.sandbox = AI_SANDBOX_READ_ONLY;
    opts.approval = AI_APPROVAL_ON_REQUEST;
    opts.has_sandbox = true;
    opts.has_approval = true;
    opts.max_turns = 20;

    const char* base_ref = NULL;
    const char* commit_sha = NULL;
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
                   "  --max-turns <n>        Max agent iterations (default: 20)\n");
            return 0;
        } else if (strcmp(a, "--base") == 0 && i + 1 < argc) {
            base_ref = argv[++i];
        } else if (strcmp(a, "--commit") == 0 && i + 1 < argc) {
            commit_sha = argv[++i];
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
            if (mt > 0 && mt <= 200) {
                opts.max_turns = mt;
                opts.has_max_turns = true;
            }
        } else if (strcmp(a, "--json") == 0) {
            opts.json_output = true;
        } else if (strcmp(a, "--thinking") == 0) {
            opts.enable_thinking = true;
            opts.has_thinking = true;
        } else if (!custom_note && a[0] != '-') {
            custom_note = a;
        } else {
            fprintf(stderr, "Unknown option: %s\n", a);
            return 1;
        }
    }
    (void)uncommitted;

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

    char git_cmd[PATH_MAX + 128];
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
        snprintf(git_cmd, sizeof(git_cmd), "git status --short && git diff HEAD");
    }

    coding_shell_result_t sres;
    coding_shell_run(ws_real, NULL, git_cmd, AI_SANDBOX_READ_ONLY, false, 8000, NULL, NULL, NULL, &sres);
    const char* diff_text = (sres.stdout_buf && sres.stdout_buf[0]) ? sres.stdout_buf : "(empty diff)";
    size_t      dlen = strlen(diff_text);
    if (dlen > 16000) {
        dlen = 16000;
    }
    size_t pcap = dlen + 1024;
    char*  prompt = (char*)malloc(pcap);
    if (!prompt) {
        coding_shell_result_free(&sres);
        pico_local_runtime_shutdown();
        return 1;
    }
    snprintf(prompt,
             pcap,
             "Perform a thorough, high-signal code review of the changes below.\n"
             "Focus on correctness bugs, security issues, edge cases, regressions, and missing tests.\n"
             "Cite concrete file paths and line numbers. Do NOT modify any files.\n%s%s\n"
             "Git diff:\n```diff\n%.*s\n```\n",
             custom_note ? "\nAdditional instructions: " : "",
             custom_note ? custom_note : "",
             (int)dlen,
             diff_text);
    coding_shell_result_free(&sres);

    ai_approval_session_cache_t cache;
    ai_approval_session_cache_init(&cache);
    csilk_json_t* history = csilk_json_array();
    char*         last_msg = NULL;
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
               "  pico-agent mcp add <name> --url <url>\n"
               "  pico-agent mcp add <name> [--] <command> [args...]\n"
               "  pico-agent mcp remove <name>\n"
               "  pico-agent mcp test <name> [--cwd <dir>]\n");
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
            fprintf(stderr, "Usage: pico-agent mcp add <name> (--url <url> | <command> [args...])\n");
            return 1;
        }
        const char* name = argv[1];
        char        err_buf[256] = {0};
        if (strcmp(argv[2], "--url") == 0) {
            if (argc < 4) {
                fprintf(stderr, "Error: --url requires a URL value\n");
                return 1;
            }
            if (coding_local_mcp_add_server(name, argv[3], NULL, 0, true, err_buf, sizeof(err_buf)) != 0) {
                fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to add MCP server");
                return 1;
            }
            printf("Added HTTP MCP server '%s' (%s)\n", name, argv[3]);
            return 0;
        }
        int cmd_idx = 2;
        if (strcmp(argv[cmd_idx], "--") == 0) {
            cmd_idx++;
        }
        if (cmd_idx >= argc) {
            fprintf(stderr, "Error: command is required\n");
            return 1;
        }
        const char*        cmd = argv[cmd_idx];
        const char* const* args = (cmd_idx + 1 < argc) ? (const char* const*)(argv + cmd_idx + 1) : NULL;
        size_t             arg_cnt = (cmd_idx + 1 < argc) ? (size_t)(argc - (cmd_idx + 1)) : 0;
        if (coding_local_mcp_add_server(name, cmd, args, arg_cnt, false, err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to add MCP server");
            return 1;
        }
        printf("Added stdio MCP server '%s' (%s)\n", name, cmd);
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

    fprintf(stderr, "Unknown mcp subcommand: %s\n", sub);
    return 1;
}
