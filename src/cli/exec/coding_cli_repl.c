#include "cli/app_server/app_server_priv.h"
#include "cli/exec/coding_cli_repl_priv.h"
#include "cli/tui/coding_tui.h"

#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/worktree/coding_worktree.h"
#include "services/ai/tools/web_search_tool.h"

#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int
run_interactive_with_opts(cli_opts_t* opts)
{
    char ws_real[PATH_MAX];
    if (!realpath(opts->cwd, ws_real)) {
        fprintf(stderr, "Error: workspace directory does not exist: %s\n", opts->cwd);
        return 1;
    }

    bool is_worktree = false;
    char wt_base_repo[PATH_MAX] = {0};
    char wt_name[128] = {0};
    if (opts->use_worktree) {
        coding_worktree_info_t wti;
        char                   wterr[256] = {0};
        if (coding_worktree_create(ws_real, opts->worktree_name, opts->worktree_base, &wti, wterr, sizeof(wterr)) != 0) {
            fprintf(stderr, "Error: failed to create worktree: %s\n", wterr[0] ? wterr : "unknown");
            return 1;
        }
        is_worktree = true;
        snprintf(wt_base_repo, sizeof(wt_base_repo), "%s", wti.base_repo);
        snprintf(wt_name, sizeof(wt_name), "%s", wti.name);
        snprintf(ws_real, sizeof(ws_real), "%s", wti.path);
        fprintf(stderr, "[worktree] %s (%s) -> %s\n", wti.name, wti.branch, wti.path);
    } else if (coding_worktree_resolve_verified_main_repo(ws_real, wt_base_repo, sizeof(wt_base_repo))) {
        is_worktree = true;
        const char* bn = strrchr(ws_real, '/');
        snprintf(wt_name, sizeof(wt_name), "%.127s", bn ? bn + 1 : ws_real);
    }

    if (opts->remote_url && opts->remote_url[0]) {
        return pico_remote_run_repl(
            opts->remote_url, opts->remote_auth_token_env, opts->model, opts->prompt);
    }

    char err_buf[256] = {0};
    if (pico_local_runtime_init(opts->config_path, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: %s\n", err_buf[0] ? err_buf : "local runtime init failed");
        return 1;
    }

    pico_coding_config_t cfg;
    if (coding_cli_apply_layered_config(ws_real, opts, &cfg) != 0) {
        pico_local_runtime_shutdown();
        return 1;
    }
    if (!opts->has_web_search && !cfg.has_web_search) {
        bool allow_default_live = true;
        pico_config_requirements_t* reqs =
            (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
        if (reqs) {
            if (pico_coding_requirements_load(reqs, false, NULL, 0) == 0 && reqs->loaded &&
                !pico_coding_requirements_allows_web_search(reqs, "live")) {
                allow_default_live = false;
            }
            free(reqs);
        }
        if (allow_default_live) {
            opts->enable_web_search = true;
            ai_web_search_set_mode("live");
        }
    }

    /* Thinking is ON by default; users opt out via config (thinking=false)
     * or the /thinking toggle. A config value still wins when present. */
    if (!opts->has_thinking && !cfg.has_thinking) {
        opts->enable_thinking = true;
    }

    if (!opts->plain && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO)) {
        pico_tui_options_t tui_opts = {
            .workspace_root = ws_real,
            .sandbox = opts->sandbox,
            .approval = opts->approval,
            .provider = opts->provider,
            .model = opts->model,
            .reasoning_effort = opts->reasoning_effort,
            .max_turns = opts->max_turns,
            .task_limits = pico_coding_config_extract_task_limits(&cfg),
            .enable_thinking = opts->enable_thinking,
            .enable_web_search = opts->enable_web_search,
            .auto_compact_pct = cfg.auto_compact_pct,
            .enable_bell = cfg.has_bell ? cfg.bell : false,
            .enable_mouse_scroll = cfg.tui_mouse_scroll,
            .no_alt_screen = opts->no_alt_screen || (cfg.has_tui_alt_screen && !cfg.tui_alt_screen),
            .theme = cfg.tui_theme[0] ? cfg.tui_theme : NULL,
            .history_disabled = cfg.history_disabled,
            .notify_cmd = cfg.notify_cmd,
            .image_count = opts->image_count,
            .resume_session_id = opts->resume_id,
            .continue_latest = opts->continue_latest,
            .open_resume_picker = opts->open_resume_picker,
            .fork_session = opts->fork_session,
            .ephemeral = opts->ephemeral,
            .context_window = cfg.context_window,
            .is_worktree = is_worktree,
            .worktree_base_repo = is_worktree ? wt_base_repo : NULL,
            .worktree_name = is_worktree ? wt_name : NULL,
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
    sa.sa_handler = coding_cli_sigint_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);

    coding_cli_repl_priv_state_t st;
    memset(&st, 0, sizeof(st));
    st.opts = opts;
    st.cfg = &cfg;
    snprintf(st.ws_real, sizeof(st.ws_real), "%s", ws_real);
    ai_approval_session_cache_init(&st.cache);
    pico_undo_stack_init(&st.undo_stack);
    st.history = csilk_json_array();
    pico_cli_session_generate_id(st.session_id, sizeof(st.session_id));
    st.cur_sandbox = opts->sandbox;
    st.cur_approval = opts->approval;
    st.cur_thinking = opts->enable_thinking;

    if (opts->model) {
        snprintf(st.cur_model, sizeof(st.cur_model), "%s", opts->model);
    }
    if (opts->provider) {
        snprintf(st.cur_provider, sizeof(st.cur_provider), "%s", opts->provider);
    }
    if (opts->reasoning_effort && strcmp(opts->reasoning_effort, "auto") != 0) {
        snprintf(st.cur_effort, sizeof(st.cur_effort), "%s", opts->reasoning_effort);
    }

    if (opts->resume_id || opts->continue_latest) {
        char target_id[64] = {0};
        if (opts->resume_id) {
            snprintf(target_id, sizeof(target_id), "%s", opts->resume_id);
        } else if (pico_cli_session_find_latest(st.ws_real, target_id, sizeof(target_id)) != 0) {
            target_id[0] = '\0';
        }
        if (target_id[0]) {
            pico_cli_session_meta_t loaded;
            csilk_json_t*           lhist = NULL;
            if (pico_cli_session_load(target_id, &loaded, &lhist) == 0 && lhist) {
                csilk_json_free(st.history);
                st.history = lhist;
                if (opts->fork_session) {
                    pico_cli_session_generate_id(st.session_id, sizeof(st.session_id));
                } else {
                    snprintf(st.session_id, sizeof(st.session_id), "%s", loaded.id);
                }
                if (!opts->model && loaded.model[0]) {
                    snprintf(st.cur_model, sizeof(st.cur_model), "%s", loaded.model);
                }
                if (!opts->provider && loaded.provider[0]) {
                    snprintf(st.cur_provider, sizeof(st.cur_provider), "%s", loaded.provider);
                }
                st.total_tokens = loaded.total_tokens;
                st.last_prompt_tokens = loaded.last_prompt_tokens;
                st.total_cost = loaded.total_cost;
            }
        }
    }

    char branch[128] = {0};
    int  dirty = 0;
    pico_cli_git_summary(st.ws_real, branch, sizeof(branch), &dirty);

    printf("pico-agent cli\n");
    printf("  workspace: %s%s%s%s\n",
           st.ws_real,
           branch[0] ? " (git: " : "",
           branch[0] ? branch : "",
           branch[0] ? ")" : "");
    if (dirty > 0) {
        printf("  dirty:     %d file(s)\n", dirty);
    }
    printf("  session:   %s%s\n", st.session_id, opts->ephemeral ? " (ephemeral)" : "");
    printf("  sandbox:   %s (%s)\n",
           ai_sandbox_mode_to_string(st.cur_sandbox),
           coding_bwrap_available() ? "bwrap" : "direct");
    printf("  approval:  %s\n", ai_approval_policy_to_string(st.cur_approval));
    printf("  commands:  /help /mode /cwd /sandbox /approval /model /effort /diff /undo /compact /status /sessions /resume /fork /skills /mcp /retry /export /init /clear /exit\n\n");

    char warn_buf[256] = {0};
    if (!pico_cli_check_provider_ready(
            st.cur_provider, NULL, 0, NULL, 0, warn_buf, sizeof(warn_buf)) &&
        warn_buf[0]) {
        fprintf(stderr, "WARN: %s\n", warn_buf);
    }

    char* ss_ctx = NULL;
    coding_hooks_run_session_start(
        st.ws_real, st.session_id, (opts->resume_id || opts->continue_latest) ? "resume" : "cli", &ss_ctx);
    free(ss_ctx);

    if (opts->prompt && opts->prompt[0]) {
        g_cli_verbose = opts->verbose;
        ai_runtime_stats_t rstats;
        memset(&rstats, 0, sizeof(rstats));
        coding_cli_run_single_turn(st.ws_real,
                                   opts->extra_writable_dirs,
                                   opts->extra_writable_dir_count,
                                   st.cur_sandbox,
                                   st.cur_approval,
                                   st.cur_provider,
                                   st.cur_model,
                                   st.cur_effort,
                                   opts->max_turns,
                                   &cfg,
                                   st.cur_thinking,
                                   opts->enable_web_search,
                                   opts->image_paths,
                                   opts->image_count,
                                   false,
                                   &st.cache,
                                   &st.undo_stack,
                                   &st.history,
                                   opts->prompt,
                                   true,
                                   &rstats,
                                   NULL);
        st.total_tokens += rstats.total_tokens;
        st.total_tool_calls += rstats.tool_calls_count;
        st.total_cost += rstats.total_cost;
        if (!opts->ephemeral) {
            coding_cli_plain_save_session(st.session_id,
                                          st.ws_real,
                                          st.cur_provider,
                                          st.cur_model,
                                          st.cur_sandbox,
                                          st.cur_approval,
                                          st.total_tokens,
                                          st.total_cost,
                                          st.history);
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

        coding_cli_repl_cmd_result_t cres = coding_cli_repl_priv_handle_cmd(&st, line);
        if (cres == CODING_CLI_REPL_CMD_EXIT) {
            break;
        }
        if (cres == CODING_CLI_REPL_CMD_HANDLED) {
            continue;
        }
        bool        is_retry_cmd = (cres == CODING_CLI_REPL_CMD_RETRY);
        const char* prompt_to_run = line;
        if (is_retry_cmd) {
            if (!st.last_failed_prompt || !st.last_failed_prompt[0]) {
                printf("No failed turn to retry.\n");
                continue;
            }
            prompt_to_run = st.last_failed_prompt;
        }
        coding_cli_repl_priv_run_turn(&st, prompt_to_run, is_retry_cmd);
    }

    coding_hooks_run_session_end(st.ws_real, st.session_id, "exit");
    free(st.last_failed_prompt);
    free(line);
    pico_undo_stack_free(&st.undo_stack);
    csilk_json_free(st.history);
    ai_approval_session_cache_free(&st.cache);
    pico_local_runtime_shutdown();
    return 0;
}

int
pico_cli_run_interactive(int argc, char** argv)
{
    cli_opts_t opts;
    if (coding_cli_parse_opts(argc, argv, &opts, true) != 0) {
        coding_cli_print_cli_usage();
        return 1;
    }
    if (opts.help) {
        coding_cli_print_cli_usage();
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
