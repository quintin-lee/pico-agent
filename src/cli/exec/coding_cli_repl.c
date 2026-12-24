#include "cli/app_server/app_server_priv.h"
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
#include "services/ai/coding/worktree/coding_worktree.h"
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

    char* ss_ctx = NULL;
    coding_hooks_run_session_start(ws_real, session_id, (opts->resume_id || opts->continue_latest) ? "resume" : "cli", &ss_ctx);
    free(ss_ctx);

    if (opts->prompt && opts->prompt[0]) {
        g_cli_verbose = opts->verbose;
        ai_runtime_stats_t st;
        memset(&st, 0, sizeof(st));
        coding_cli_run_single_turn(ws_real,
                        opts->extra_writable_dirs,
                        opts->extra_writable_dir_count,
                        cur_sandbox,
                        cur_approval,
                        cur_provider,
                        cur_model,
                        cur_effort,
                        opts->max_turns,
                        &cfg,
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
            coding_cli_plain_save_session(session_id,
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
            coding_cli_print_cli_usage();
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
                                 coding_cli_shell_print_chunk,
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
                if (coding_cli_shell_escape_single_quoted(line + 6, escaped, sizeof(escaped))) {
                    snprintf(cmd, sizeof(cmd), "git diff HEAD -- %s", escaped);
                    coding_shell_result_t sres;
                    coding_shell_run(ws_real,
                                     NULL,
                                     cmd,
                                     AI_SANDBOX_READ_ONLY,
                                     false,
                                     4000,
                                     NULL,
                                     coding_cli_shell_print_chunk,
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
                coding_cli_truncate_history_to(&history, hlen);
                coding_cli_plain_save_session(session_id,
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
                    coding_cli_plain_save_session(session_id,
                                       ws_real,
                                       cur_provider,
                                       cur_model,
                                       cur_sandbox,
                                       cur_approval,
                                       total_tokens,
                                       total_cost,
                                       history);
                }
                if (cres.tokens_before > cres.tokens_after && cres.tokens_before > 0) {
                    size_t pct = ((cres.tokens_before - cres.tokens_after) * 100) / cres.tokens_before;
                    printf("Compacted %zu message(s) (%s) (~%zu -> ~%zu est. tokens, -%zu%%).\n",
                           cres.messages_compacted,
                           cres.strategy_name,
                           cres.tokens_before,
                           cres.tokens_after,
                           pct);
                } else {
                    printf("Compacted %zu message(s) (%s) (~%zu -> ~%zu est. tokens).\n",
                           cres.messages_compacted,
                           cres.strategy_name,
                           cres.tokens_before,
                           cres.tokens_after);
                }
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
                coding_cli_plain_save_session(session_id,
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
                int    eff_cw = coding_compact_resolve_context_window_for_model(cfg.context_window, cur_model);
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
                        if (cres.tokens_before > cres.tokens_after && cres.tokens_before > 0) {
                            size_t pct = ((cres.tokens_before - cres.tokens_after) * 100) / cres.tokens_before;
                            printf("[auto-compact] %zu message(s) compacted (%s) (~%zu -> ~%zu est. tokens, -%zu%%).\n",
                                   cres.messages_compacted,
                                   cres.strategy_name,
                                   cres.tokens_before,
                                   cres.tokens_after,
                                   pct);
                        } else {
                            printf("[auto-compact] %zu message(s) compacted (%s) (~%zu -> ~%zu est. tokens).\n",
                                   cres.messages_compacted,
                                   cres.strategy_name,
                                   cres.tokens_before,
                                   cres.tokens_after);
                        }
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
            int trc = coding_cli_run_single_turn(ws_real,
                                      opts->extra_writable_dirs,
                                      opts->extra_writable_dir_count,
                                      cur_sandbox,
                                      cur_approval,
                                      cur_provider,
                                      cur_model,
                                      cur_effort,
                                      opts->max_turns,
                                      &cfg,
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
            coding_hooks_run_notification(ws_real,
                                          session_id,
                                          trc == 0 ? "turn_complete" : "turn_error",
                                          "repl",
                                          trc == 0 ? "Turn completed" : "Turn failed");
            if (cfg.notify_cmd[0]) {
                pico_cli_fire_notify(cfg.notify_cmd, session_id, ws_real, trc == 0 ? "ok" : "error", st.total_tokens, "", false);
            }
            if (!opts->ephemeral) {
                coding_cli_plain_save_session(session_id,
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

    coding_hooks_run_session_end(ws_real, session_id, "exit");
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
