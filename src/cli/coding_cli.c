#include "cli/coding_cli.h"
#include "cli/coding_tui.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/coding_context.h"
#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/coding/coding_types.h"
#include "services/ai/policy/permission.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/registry.h"

#include <curl/curl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    if (explicit_config_path && explicit_config_path[0]) {
        if (!file_readable(explicit_config_path)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "config file not readable: %s", explicit_config_path);
            }
            curl_global_cleanup();
            return -1;
        }
        snprintf(resolved_cfg, sizeof(resolved_cfg), "%s", explicit_config_path);
    } else {
        const char* env_cfg = getenv("AI_CONFIG");
        if (env_cfg && file_readable(env_cfg)) {
            snprintf(resolved_cfg, sizeof(resolved_cfg), "%s", env_cfg);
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
        }
    }

    if (resolved_cfg[0]) {
        setenv("AI_CONFIG", resolved_cfg, 1);
    }

    ai_config_provider_init(NULL);
    ai_tool_registry_init();
    ai_permission_set_user_role(1, AI_USER_ROLE_ADMIN);
    return 0;
}

void
pico_local_runtime_shutdown(void)
{
    ai_config_provider_shutdown();
    curl_global_cleanup();
}

typedef struct {
    const char*          cwd;
    ai_sandbox_mode_t    sandbox;
    ai_approval_policy_t approval;
    const char*          model;
    const char*          provider;
    const char*          config_path;
    int                  max_turns;
    bool                 json_output;
    bool                 enable_thinking;
    bool                 plain;
    bool                 help;
    const char*          prompt;
} cli_opts_t;

static void
print_exec_usage(void)
{
    printf("Usage: pico-agent exec [options] <prompt>\n"
           "Options:\n"
           "  --cwd <dir>         Workspace directory (default: .)\n"
           "  --sandbox <mode>    read-only | workspace-write | danger-full-access\n"
           "  --approval <policy> untrusted | on-request | on-failure | never\n"
           "  --model <name>      Override model name\n"
           "  --provider <id>     Override provider id\n"
           "  --max-turns <n>     Max agent iterations (default: 40)\n"
           "  --config <path>     Path to ai.json config file\n"
           "  --thinking          Enable reasoning/thinking output\n"
           "  --json              Emit NDJSON events on stdout\n"
           "  --help              Show this help message\n");
}

static void
print_cli_usage(void)
{
    printf("Usage: pico-agent cli [options]\n"
           "Options:\n"
           "  --cwd <dir>         Workspace directory (default: .)\n"
           "  --sandbox <mode>    read-only | workspace-write | danger-full-access\n"
           "  --approval <policy> untrusted | on-request | on-failure | never\n"
           "  --model <name>      Override model name\n"
           "  --provider <id>     Override provider id\n"
           "  --max-turns <n>     Max agent iterations (default: 40)\n"
           "  --config <path>     Path to ai.json config file\n"
           "  --thinking          Enable reasoning/thinking output\n"
           "  --plain             Use line-oriented REPL instead of full-screen TUI\n"
           "  --help              Show this help message\n"
           "REPL commands: /help /cwd /sandbox /approval /model /diff /thinking /clear /exit\n");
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
        } else if (strcmp(a, "--cwd") == 0 && i + 1 < argc) {
            opts->cwd = argv[++i];
        } else if (strcmp(a, "--sandbox") == 0 && i + 1 < argc) {
            opts->sandbox = ai_sandbox_mode_from_string(argv[++i]);
        } else if (strcmp(a, "--approval") == 0 && i + 1 < argc) {
            opts->approval = ai_approval_policy_from_string(argv[++i]);
        } else if (strcmp(a, "--model") == 0 && i + 1 < argc) {
            opts->model = argv[++i];
        } else if (strcmp(a, "--provider") == 0 && i + 1 < argc) {
            opts->provider = argv[++i];
        } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            opts->config_path = argv[++i];
        } else if (strcmp(a, "--max-turns") == 0 && i + 1 < argc) {
            int mt = atoi(argv[++i]);
            if (mt > 0 && mt <= 200) {
                opts->max_turns = mt;
            }
        } else if (strcmp(a, "--json") == 0) {
            opts->json_output = true;
        } else if (strcmp(a, "--thinking") == 0) {
            opts->enable_thinking = true;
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

typedef struct {
    bool   json_output;
    bool   interactive_tty;
    char*  accumulated;
    size_t acc_len;
    size_t acc_cap;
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
    if (st->json_output) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "id", id ? id : "");
        csilk_json_add_string(o, "name", name ? name : "");
        csilk_json_add_string(o, "arguments", args_json ? args_json : "");
        emit_ndjson_event("tool_call", o);
    } else {
        fprintf(stderr, "\n[tool] %s %s\n", name ? name : "", args_json ? args_json : "");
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
cli_on_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->json_output) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "id", id ? id : "");
        csilk_json_add_string(o, "name", name ? name : "");
        csilk_json_add_string(o, "result", result_json ? result_json : "");
        emit_ndjson_event("tool_result", o);
    } else {
        size_t rlen = result_json ? strlen(result_json) : 0;
        fprintf(stderr, "[done] %s (%zu bytes)\n", name ? name : "", rlen);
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

static int
run_single_turn(const char*                  workspace_root,
                ai_sandbox_mode_t            sandbox,
                ai_approval_policy_t         approval,
                const char*                  provider,
                const char*                  model,
                int                          max_turns,
                bool                         enable_thinking,
                bool                         json_output,
                ai_approval_session_cache_t* approval_cache,
                csilk_json_t*                history,
                const char*                  prompt,
                bool                         interactive_tty)
{
    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    rctx.user_id = 1;
    rctx.session_id = 0;
    rctx.enable_coding_tools = true;
    snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", workspace_root);
    rctx.sandbox_mode = sandbox;
    rctx.approval_policy = approval;
    rctx.approval_cache = approval_cache;
    rctx.limits.max_iterations = max_turns;
    rctx.cancel_token = &g_cli_cancel;
    if (provider && provider[0]) {
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "%s", provider);
    }
    if (model && model[0]) {
        snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", model);
    }
    if (enable_thinking) {
        rctx.has_enable_thinking = true;
        rctx.enable_thinking = true;
    }

    csilk_json_t* user_msg = csilk_json_object();
    csilk_json_add_string(user_msg, "role", "user");
    csilk_json_add_string(user_msg, "content", prompt);
    csilk_json_array_append(history, user_msg);

    csilk_json_free(rctx.messages);
    rctx.messages = csilk_json_copy(history);

    cli_stream_state_t st = {
        .json_output = json_output,
        .interactive_tty = interactive_tty,
        .accumulated = NULL,
        .acc_len = 0,
        .acc_cap = 0,
    };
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
    };

    g_cli_cancel = false;
    g_cli_in_turn = true;
    ai_runtime_status_t status = ai_runtime_execute_stream(NULL, &rctx, &cbs, &st);
    g_cli_in_turn = false;

    if (st.accumulated && st.accumulated[0]) {
        csilk_json_t* asst_msg = csilk_json_object();
        csilk_json_add_string(asst_msg, "role", "assistant");
        csilk_json_add_string(asst_msg, "content", st.accumulated);
        csilk_json_array_append(history, asst_msg);
    }

    free(st.accumulated);
    ai_runtime_context_free(&rctx);
    return (status.code == AI_RUNTIME_ERR_OK) ? 0 : 1;
}

int
pico_cli_run_exec(int argc, char** argv)
{
    cli_opts_t opts;
    if (parse_cli_opts(argc, argv, &opts, true) != 0) {
        print_exec_usage();
        return 1;
    }
    if (opts.help) {
        print_exec_usage();
        return 0;
    }

    char* stdin_prompt = NULL;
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

    char err_buf[256] = {0};
    if (pico_local_runtime_init(opts.config_path, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: %s\n", err_buf[0] ? err_buf : "local runtime init failed");
        free(stdin_prompt);
        return 1;
    }

    if (!opts.plain && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO)) {
        pico_tui_options_t tui_opts = {
            .workspace_root = ws_real,
            .sandbox = opts.sandbox,
            .approval = opts.approval,
            .provider = opts.provider,
            .model = opts.model,
            .max_turns = opts.max_turns,
            .enable_thinking = opts.enable_thinking,
        };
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
    csilk_json_t* history = csilk_json_array();

    bool has_tty = (access("/dev/tty", R_OK | W_OK) == 0);
    int  rc = run_single_turn(ws_real,
                             opts.sandbox,
                             opts.approval,
                             opts.provider,
                             opts.model,
                             opts.max_turns,
                             opts.enable_thinking,
                             opts.json_output,
                             &cache,
                             history,
                             prompt,
                             has_tty && !opts.json_output);

    csilk_json_free(history);
    ai_approval_session_cache_free(&cache);
    pico_local_runtime_shutdown();
    free(stdin_prompt);
    return rc;
}

int
pico_cli_run_interactive(int argc, char** argv)
{
    cli_opts_t opts;
    if (parse_cli_opts(argc, argv, &opts, false) != 0) {
        print_cli_usage();
        return 1;
    }
    if (opts.help) {
        print_cli_usage();
        return 0;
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

    if (!opts.plain && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO)) {
        pico_tui_options_t tui_opts = {
            .workspace_root = ws_real,
            .sandbox = opts.sandbox,
            .approval = opts.approval,
            .provider = opts.provider,
            .model = opts.model,
            .max_turns = opts.max_turns,
            .enable_thinking = opts.enable_thinking,
        };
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
    csilk_json_t* history = csilk_json_array();
    char          cur_model[128] = {0};
    char          cur_provider[64] = {0};
    if (opts.model) {
        snprintf(cur_model, sizeof(cur_model), "%s", opts.model);
    }
    if (opts.provider) {
        snprintf(cur_provider, sizeof(cur_provider), "%s", opts.provider);
    }
    ai_sandbox_mode_t    cur_sandbox = opts.sandbox;
    ai_approval_policy_t cur_approval = opts.approval;

    char* branch = NULL;
    coding_get_git_diff(ws_real, &branch, NULL, NULL);
    printf("pico-agent cli\n");
    printf("  workspace: %s%s%s\n",
           ws_real,
           (branch && branch[0]) ? " (git: " : "",
           (branch && branch[0]) ? branch : "");
    if (branch && branch[0]) {
        printf("  branch:    %s\n", branch);
    }
    printf("  sandbox:   %s (%s)\n",
           ai_sandbox_mode_to_string(cur_sandbox),
           coding_bwrap_available() ? "bwrap" : "direct");
    printf("  approval:  %s\n", ai_approval_policy_to_string(cur_approval));
    printf("  commands:  /help /cwd /sandbox /approval /model /diff /clear /exit\n\n");
    free(branch);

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
        } else if (strcmp(line, "/clear") == 0) {
            csilk_json_free(history);
            history = csilk_json_array();
            ai_approval_session_cache_clear(&cache);
            printf("Conversation and session approvals cleared.\n");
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
        } else if (strncmp(line, "/model ", 7) == 0) {
            snprintf(cur_model, sizeof(cur_model), "%s", line + 7);
            printf("Model set to: %s\n", cur_model);
        } else if (strcmp(line, "/diff") == 0) {
            char* br = NULL;
            char* st = NULL;
            char* df = NULL;
            coding_get_git_diff(ws_real, &br, &st, &df);
            printf("Branch: %s\n%s\n%s\n", br ? br : "", st ? st : "", df ? df : "");
            free(br);
            free(st);
            free(df);
        } else {
            run_single_turn(ws_real,
                            cur_sandbox,
                            cur_approval,
                            cur_provider,
                            cur_model,
                            opts.max_turns,
                            opts.enable_thinking,
                            false,
                            &cache,
                            history,
                            line,
                            true);
        }
    }

    free(line);
    csilk_json_free(history);
    ai_approval_session_cache_free(&cache);
    pico_local_runtime_shutdown();
    return 0;
}
