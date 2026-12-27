#include "cli/app_server/app_server_priv.h"
#include "cli/exec/coding_cli_exec_run_priv.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"
#include "cli/session/coding_session_notify.h"

#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/worktree/coding_worktree.h"
#include "services/ai/policy/permission.h"
#include "services/ai/runtime/loop.h"

#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
pico_cli_run_exec(int argc, char** argv)
{
    if (argc > 0 && strcmp(argv[0], "review") == 0) {
        return pico_cli_run_review(argc - 1, argv + 1);
    }
    bool is_exec_resume = false;
    if (argc > 0 && strcmp(argv[0], "resume") == 0) {
        is_exec_resume = true;
        argc--;
        argv++;
    }

    cli_opts_t opts;
    if (is_exec_resume) {
        if (coding_cli_exec_run_priv_parse_resume_opts(argc, argv, &opts) != 0) {
            return 1;
        }
    } else if (coding_cli_parse_opts(argc, argv, &opts, true) != 0) {
        coding_cli_print_exec_usage();
        return 1;
    }

    if (opts.help) {
        coding_cli_print_exec_usage();
        return 0;
    }

    char*       stdin_prompt = NULL;
    const char* prompt = opts.prompt;
    if (!prompt || strcmp(prompt, "-") == 0) {
        if (!isatty(STDIN_FILENO) || (prompt && strcmp(prompt, "-") == 0)) {
            stdin_prompt = coding_cli_read_stdin_all();
            prompt = stdin_prompt;
        }
    }
    if (!prompt || !prompt[0]) {
        fprintf(stderr, "Error: prompt is required for `pico-agent exec`\n");
        free(stdin_prompt);
        coding_cli_print_exec_usage();
        return 1;
    }

    char ws_real[PATH_MAX];
    if (!realpath(opts.cwd, ws_real)) {
        fprintf(stderr, "Error: workspace directory does not exist: %s\n", opts.cwd);
        free(stdin_prompt);
        return 1;
    }

    char wt_base_repo[PATH_MAX] = {0};
    char wt_name[128] = {0};
    if (opts.use_worktree) {
        coding_worktree_info_t wti;
        char                   wterr[256] = {0};
        if (coding_worktree_create(ws_real, opts.worktree_name, opts.worktree_base, &wti, wterr, sizeof(wterr)) != 0) {
            fprintf(stderr, "Error: failed to create worktree: %s\n", wterr[0] ? wterr : "unknown");
            free(stdin_prompt);
            return 1;
        }
        snprintf(wt_base_repo, sizeof(wt_base_repo), "%s", wti.base_repo);
        snprintf(wt_name, sizeof(wt_name), "%s", wti.name);
        snprintf(ws_real, sizeof(ws_real), "%s", wti.path);
        if (!opts.json_output) {
            fprintf(stderr, "[worktree] %s (%s) -> %s\n", wti.name, wti.branch, wti.path);
        }
    }

    char*         schema_wrapped_prompt = NULL;
    csilk_json_t* parsed_output_schema = NULL;
    if (opts.output_schema_path && opts.output_schema_path[0]) {
        if (coding_cli_exec_run_priv_load_output_schema(
                opts.output_schema_path, prompt, &parsed_output_schema, &schema_wrapped_prompt) != 0) {
            free(stdin_prompt);
            return 1;
        }
        if (schema_wrapped_prompt) {
            prompt = schema_wrapped_prompt;
        }
    }

    if (opts.remote_url && opts.remote_url[0]) {
        int rrc = pico_remote_run_exec(opts.remote_url,
                                       opts.remote_auth_token_env,
                                       opts.model,
                                       prompt,
                                       opts.json_output,
                                       opts.output_last_message);
        csilk_json_free(parsed_output_schema);
        free(schema_wrapped_prompt);
        free(stdin_prompt);
        return rrc;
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
    if (coding_cli_apply_layered_config(ws_real, &opts, &cfg) != 0) {
        csilk_json_free(parsed_output_schema);
        free(schema_wrapped_prompt);
        free(stdin_prompt);
        pico_local_runtime_shutdown();
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = coding_cli_sigint_handler;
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
    char*       effective_prompt = NULL;
    const char* turn_prompt = prompt;
    int         hrc = coding_cli_exec_run_priv_prepare_hooks_prompt(
        ws_real, session_id, is_exec_resume, prompt, &effective_prompt);
    if (hrc != 0) {
        csilk_json_free(history);
        ai_approval_session_cache_free(&cache);
        pico_local_runtime_shutdown();
        csilk_json_free(parsed_output_schema);
        free(schema_wrapped_prompt);
        free(stdin_prompt);
        return hrc;
    }
    if (effective_prompt) {
        turn_prompt = effective_prompt;
    }
    char* last_msg = NULL;
    int   rc = coding_cli_run_single_turn(ws_real,
                                          opts.extra_writable_dirs,
                                          opts.extra_writable_dir_count,
                                          opts.sandbox,
                                          opts.approval,
                                          opts.provider,
                                          opts.model,
                                          opts.reasoning_effort,
                                          opts.max_turns,
                                          &cfg,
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
    coding_hooks_run_notification(ws_real,
                                  session_id,
                                  rc == 0 ? "turn_complete" : "turn_error",
                                  "exec",
                                  rc == 0 ? "Execution completed" : "Execution failed");
    /* Smart turn-finished notification (JeikCode notify.rs port): terminal
     * native protocol (Kitty/WezTerm/Ghostty/iTerm2) with bell fallback.
     * exec runs are focus-unknown (no DEC 1004 feed); terminals suppress
     * notifications for focused windows themselves. Gated on 5s minimum. */
    if (has_tty && !opts.json_output) {
        pico_cli_notify_turn_finished(
            (long)stats.elapsed_ms, 5000, stats.tool_calls_count, (long)stats.total_tokens,
            rc == 0 ? "ok" : "error", STDOUT_FILENO);
    }
    if (cfg.notify_cmd[0]) {
        pico_cli_fire_notify(cfg.notify_cmd,
                             session_id,
                             ws_real,
                             rc == 0 ? "ok" : "error",
                             stats.total_tokens,
                             last_msg ? last_msg : "",
                             true);
    }

    (void)opts.color_mode;
    if (!coding_cli_exec_run_priv_is_git_repo(ws_real) && !opts.skip_git_repo_check &&
        !opts.json_output) {
        fprintf(stderr, "[note] workspace is not a git repository (use --skip-git-repo-check to silence)\n");
        fflush(stderr);
    }
    if (wt_name[0] && wt_base_repo[0] && !opts.json_output) {
        fprintf(stderr,
                "[worktree] %s (%s) — manage via: pico-agent worktree diff/apply/merge/clean -C %s %s\n",
                wt_name,
                ws_real,
                wt_base_repo,
                wt_name);
        fflush(stderr);
    }

    if (opts.output_last_message && opts.output_last_message[0] && last_msg) {
        if (coding_cli_write_output_file_atomic(opts.output_last_message, last_msg) != 0) {
            fprintf(stderr, "Error: failed to write --output-last-message: %s\n", opts.output_last_message);
            rc = 1;
        }
    }
    if (rc == 0 && parsed_output_schema) {
        if (coding_cli_exec_run_priv_repair_output_schema(
                ws_real, &opts, &cache, &history, parsed_output_schema, &stats, &last_msg) != 0) {
            rc = 1;
        }
    }

    if (!opts.ephemeral && csilk_json_array_size(history) > 0) {
        total_tokens += stats.total_tokens;
        total_cost += stats.total_cost;
        coding_cli_plain_save_session(session_id,
                                      ws_real,
                                      opts.provider,
                                      opts.model,
                                      opts.sandbox,
                                      opts.approval,
                                      total_tokens,
                                      total_cost,
                                      history);
    }

    coding_hooks_run_session_end(ws_real, session_id, rc == 0 ? "exit" : "error");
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
