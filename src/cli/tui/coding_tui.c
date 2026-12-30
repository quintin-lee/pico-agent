#include "cli/tui/coding_tui_priv.h"
#include "cli/config/coding_config.h"
#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

int
pico_tui_run(const pico_tui_options_t* opts)
{
    if (!opts || !opts->workspace_root) {
        return 1;
    }
    setlocale(LC_ALL, "");

    if (tcgetattr(STDIN_FILENO, &g_orig_termios) != 0) {
        return 1;
    }

    tui_app_t app;
    memset(&app, 0, sizeof(app));
    app.wake_pipe[0] = -1;
    app.wake_pipe[1] = -1;
    app.hist_pos = -1;
    pthread_mutex_init(&app.state_lock, NULL);
    pthread_cond_init(&app.approval_cond, NULL);
    pthread_cond_init(&app.user_input_cond, NULL);
    app.status_show_git = true;
    app.status_show_tokens = true;
    app.status_show_effort = true;
    {
        const char* nc = getenv("NO_COLOR");
        snprintf(app.theme, sizeof(app.theme), "%s", (nc && nc[0]) ? "mono" : "codex");
    }
    ai_approval_session_cache_init(&app.approval_cache);
    pico_undo_stack_init(&app.undo_stack);
    app.history = csilk_json_array();
    pico_cli_session_generate_id(app.session_id, sizeof(app.session_id));

    snprintf(app.workspace_root, sizeof(app.workspace_root), "%s", opts->workspace_root);
    app.sandbox = opts->sandbox;
    app.approval = opts->approval;
    app.max_turns = opts->max_turns > 0 ? opts->max_turns : AI_CODING_DEFAULT_MAX_TURNS;
    app.task_limits = opts->task_limits;
    app.context_window = opts->context_window;
    app.ephemeral = opts->ephemeral;
    app.extra_writable_dir_count = 0;
    for (size_t ei = 0;
         ei < opts->extra_writable_dir_count && ei < AI_MAX_EXTRA_WRITABLE_DIRS;
         ei++) {
        if (opts->extra_writable_dirs[ei] && opts->extra_writable_dirs[ei][0]) {
            snprintf(app.extra_writable_dirs[app.extra_writable_dir_count++],
                     PATH_MAX,
                     "%s",
                     opts->extra_writable_dirs[ei]);
        }
    }
    app.enable_thinking = opts->enable_thinking;
    app.show_thinking = opts->enable_thinking;
    app.enable_web_search = opts->enable_web_search;
    app.no_alt_screen = opts->no_alt_screen;
    {
        pico_coding_config_t scfg;
        pico_coding_config_load(app.workspace_root, NULL, &scfg);
        app.enable_subagents = scfg.has_subagents_enabled ? scfg.subagents_enabled : true;
        app.enable_memories = scfg.has_memories_enabled ? scfg.memories_enabled : true;
        snprintf(app.subagent_auto_mode,
                 sizeof(app.subagent_auto_mode),
                 "%s",
                 scfg.has_subagent_auto_mode ? scfg.subagent_auto_mode : "auto");
        snprintf(app.service_tier, sizeof(app.service_tier), "%s", scfg.service_tier);
        snprintf(app.reasoning_summary, sizeof(app.reasoning_summary), "%s", scfg.model_reasoning_summary);
        coding_context_set_model_wire_opts(app.service_tier, app.reasoning_summary);
        coding_subagent_set_limits(scfg.subagent_max_concurrent,
                                   scfg.subagent_max_depth,
                                   scfg.subagent_default_max_turns);
        coding_subagent_set_job_max_runtime(scfg.subagent_job_max_runtime_sec);
        coding_subagent_set_auto_mode(
            coding_subagent_auto_mode_from_string(app.subagent_auto_mode));
        if (app.enable_web_search) {
            if (strcmp(scfg.web_search_mode, "cached") == 0) {
                ai_web_search_set_mode("cached");
            } else {
                ai_web_search_set_mode("live");
            }
        } else {
            ai_web_search_set_mode("disabled");
        }
        if (scfg.tui_theme[0]) {
            const char* nc = getenv("NO_COLOR");
            if (!(nc && nc[0])) {
                const char* norm = tui_theme_normalize(scfg.tui_theme);
                if (norm) {
                    snprintf(app.theme, sizeof(app.theme), "%s", norm);
                }
            }
        }
        if (opts->theme && opts->theme[0]) {
            const char* nc = getenv("NO_COLOR");
            if (!(nc && nc[0])) {
                const char* norm = tui_theme_normalize(opts->theme);
                if (norm) {
                    snprintf(app.theme, sizeof(app.theme), "%s", norm);
                }
            }
        }
    }
    app.auto_compact_pct = (opts->auto_compact_pct == 0) ? 80 : opts->auto_compact_pct;
    app.is_worktree = opts->is_worktree;
    if (opts->worktree_base_repo && opts->worktree_base_repo[0]) {
        snprintf(app.worktree_base_repo, sizeof(app.worktree_base_repo), "%s", opts->worktree_base_repo);
    }
    if (opts->worktree_name && opts->worktree_name[0]) {
        snprintf(app.worktree_name, sizeof(app.worktree_name), "%s", opts->worktree_name);
    }
    app.enable_bell = opts->enable_bell;
    app.mouse_scroll_enabled = opts->enable_mouse_scroll;
    app.history_disabled = opts->history_disabled;
    coding_context_get_personality(app.personality, sizeof(app.personality));
    if (opts->notify_cmd && opts->notify_cmd[0]) {
        snprintf(app.notify_cmd, sizeof(app.notify_cmd), "%s", opts->notify_cmd);
    }
    for (size_t ii = 0; ii < opts->image_count && ii < AI_VISION_MAX_IMAGES; ii++) {
        if (opts->image_paths[ii] && opts->image_paths[ii][0]) {
            char resolved[PATH_MAX];
            char ierr[256] = {0};
            if (coding_resolve_path(app.workspace_root, opts->image_paths[ii], false, true, false, resolved, sizeof(resolved), ierr, sizeof(ierr)) == 0 &&
                access(resolved, R_OK) == 0) {
                snprintf(app.pending_images[app.pending_image_count++], PATH_MAX, "%s", resolved);
            }
        }
    }
    app.bwrap_ok = coding_bwrap_available();
    app.landlock_ok = coding_landlock_available();
    app.landlock_abi = coding_landlock_abi_version();
    coding_hooks_run_session_start(
        app.workspace_root,
        app.session_id,
        (opts->resume_session_id || opts->continue_latest) ? "resume" : "tui",
        &app.session_start_hook_ctx);
    char prov_eff[64] = {0};
    char model_eff[128] = {0};
    char prov_warn[256] = {0};
    bool prov_ready = pico_cli_check_provider_ready(
        opts->provider, prov_eff, sizeof(prov_eff), model_eff, sizeof(model_eff), prov_warn, sizeof(prov_warn));
    if (opts->provider) {
        snprintf(app.provider, sizeof(app.provider), "%s", opts->provider);
    } else if (prov_eff[0]) {
        snprintf(app.provider, sizeof(app.provider), "%s", prov_eff);
    }
    if (opts->model) {
        snprintf(app.model, sizeof(app.model), "%s", opts->model);
    } else if (model_eff[0]) {
        snprintf(app.model, sizeof(app.model), "%s", model_eff);
    }
    if (opts->reasoning_effort && opts->reasoning_effort[0] &&
        strcmp(opts->reasoning_effort, "auto") != 0) {
        snprintf(app.reasoning_effort, sizeof(app.reasoning_effort), "%s", opts->reasoning_effort);
    }

    if (pipe(app.wake_pipe) == 0) {
        for (int k = 0; k < 2; k++) {
            int fl = fcntl(app.wake_pipe[k], F_GETFL, 0);
            if (fl >= 0) {
                (void)fcntl(app.wake_pipe[k], F_SETFL, fl | O_NONBLOCK);
            }
            int ffl = fcntl(app.wake_pipe[k], F_GETFD, 0);
            if (ffl >= 0) {
                (void)fcntl(app.wake_pipe[k], F_SETFD, ffl | FD_CLOEXEC);
            }
        }
        g_wake_write_fd = app.wake_pipe[1];
    }
    coding_subagent_set_event_callback(tui_on_subagent_event, &app);

    atexit(tui_restore_terminal);
    app.hist_count = app.history_disabled
                         ? 0
                         : (int)pico_cli_history_load(app.input_hist, TUI_MAX_INPUT_HIST);
    tui_enter_raw_screen(app.mouse_scroll_enabled, !app.no_alt_screen);

    g_fatal_sig = 0;
    g_resize_flag = 0;
    g_cont_flag = 0;
    struct sigaction sa_winch;
    memset(&sa_winch, 0, sizeof(sa_winch));
    sa_winch.sa_handler = tui_sigwinch_handler;
    sigemptyset(&sa_winch.sa_mask);
    sigaction(SIGWINCH, &sa_winch, NULL);

    struct sigaction sa_cont;
    memset(&sa_cont, 0, sizeof(sa_cont));
    sa_cont.sa_handler = tui_sigcont_handler;
    sigemptyset(&sa_cont.sa_mask);
    sigaction(SIGCONT, &sa_cont, NULL);

    struct sigaction sa_term;
    memset(&sa_term, 0, sizeof(sa_term));
    sa_term.sa_handler = tui_fatal_sig_handler;
    sigemptyset(&sa_term.sa_mask);
    sigaction(SIGTERM, &sa_term, NULL);
    sigaction(SIGHUP, &sa_term, NULL);

    tui_refresh_git_summary(&app);
    tui_update_winsize(&app);

    pthread_mutex_lock(&app.state_lock);
    tui_add_entry_locked(&app, ENTRY_BANNER, "", "");
    app.scroll_offset = 0;
    app.scroll_target_entry = -1;
    pthread_mutex_unlock(&app.state_lock);

    if (!prov_ready && prov_warn[0]) {
        tui_add_error_msg(&app, prov_warn);
    }

    if (opts->resume_session_id || opts->continue_latest) {
        char target_id[64] = {0};
        if (opts->resume_session_id) {
            snprintf(target_id, sizeof(target_id), "%s", opts->resume_session_id);
        } else if (pico_cli_session_find_latest(app.workspace_root, target_id, sizeof(target_id)) != 0) {
            target_id[0] = '\0';
        }
        if (target_id[0]) {
            pico_cli_session_meta_t loaded;
            csilk_json_t*           lhist = NULL;
            if (pico_cli_session_load(target_id, &loaded, &lhist) == 0 && lhist) {
                pthread_mutex_lock(&app.state_lock);
                csilk_json_free(app.history);
                app.history = lhist;
                if (opts->fork_session) {
                    pico_cli_session_generate_id(app.session_id, sizeof(app.session_id));
                } else {
                    snprintf(app.session_id, sizeof(app.session_id), "%s", loaded.id);
                }
                if (!opts->model && loaded.model[0]) {
                    snprintf(app.model, sizeof(app.model), "%s", loaded.model);
                }
                if (!opts->provider && loaded.provider[0]) {
                    snprintf(app.provider, sizeof(app.provider), "%s", loaded.provider);
                }
                app.session_total_tokens = loaded.total_tokens;
                app.compact_count = loaded.compact_count;
                app.last_prompt_tokens = loaded.last_prompt_tokens;
                app.session_cost = loaded.total_cost;
                tui_rebuild_transcript_from_history_locked(&app);
                char rmsg[180];
                snprintf(rmsg,
                         sizeof(rmsg),
                         "%s session %s (%zu messages).",
                         opts->fork_session ? "Forked" : "Resumed",
                         app.session_id,
                         csilk_json_array_size(app.history));
                tui_add_entry_locked(&app, ENTRY_SYSTEM, "", rmsg);
                pthread_mutex_unlock(&app.state_lock);
            }
        }
    }

    if (opts->initial_prompt && opts->initial_prompt[0]) {
        tui_start_turn(&app, opts->initial_prompt);
    } else if (opts->open_resume_picker) {
        tui_modal_open_resume(&app);
    }

    tui_render_frame(&app);

    while (!app.quit_requested && !g_fatal_sig) {
        struct pollfd pfds[2];
        nfds_t        nfds = 0;
        pfds[nfds].fd = STDIN_FILENO;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
        int wake_idx = -1;
        if (app.wake_pipe[0] >= 0) {
            wake_idx = (int)nfds;
            pfds[nfds].fd = app.wake_pipe[0];
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int timeout_ms = 100;
        if (app.esc_pending) {
            int64_t el = elapsed_ms_since(&app.esc_since);
            if (el >= TUI_ESC_TIMEOUT_MS) {
                tui_process_in_buf(&app, true);
                if (app.dirty) {
                    tui_render_frame(&app);
                }
                continue;
            }
            int rem = (int)(TUI_ESC_TIMEOUT_MS - el);
            timeout_ms = rem < 1 ? 1 : rem;
        }

        int prc = poll(pfds, nfds, timeout_ms);
        if (g_fatal_sig) {
            break;
        }
        if (g_resize_flag) {
            g_resize_flag = 0;
            tui_update_winsize(&app);
        }
        if (g_cont_flag) {
            g_cont_flag = 0;
            if (!g_term_raw_active) {
                tui_enter_raw_screen(app.mouse_scroll_enabled, !app.no_alt_screen);
            }
            tui_update_winsize(&app);
            app.dirty = true;
        }
        if (prc > 0 && wake_idx >= 0 && (pfds[wake_idx].revents & POLLIN)) {
            char drain[64];
            while (read(app.wake_pipe[0], drain, sizeof(drain)) > 0) {
            }
        }
        if (prc > 0 && (pfds[0].revents & POLLIN)) {
            char    ibuf[2048];
            ssize_t n = read(STDIN_FILENO, ibuf, sizeof(ibuf) - 1);
            if (n > 0) {
                ibuf[n] = '\0';
                tui_handle_input_buf(&app, ibuf, (size_t)n);
            } else if (n == 0) {
                app.quit_requested = true;
                break;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                app.quit_requested = true;
                break;
            }
        } else if (prc > 0 && (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL))) {
            app.quit_requested = true;
            break;
        } else if (prc == 0) {
            if (app.esc_pending && elapsed_ms_since(&app.esc_since) >= TUI_ESC_TIMEOUT_MS) {
                tui_process_in_buf(&app, true);
            }
            pthread_mutex_lock(&app.state_lock);
            if (app.turn_running || app.has_running_subagents) {
                app.spinner_idx = (app.spinner_idx + 1) % 10;
                app.dirty = true;
            }
            if (app.toast_msg[0] && tui_monotonic_ms() >= app.toast_until_ms) {
                app.toast_msg[0] = '\0';
                app.dirty = true;
            }
            pthread_mutex_unlock(&app.state_lock);
        }

        /* Auto-submit queued prompt once previous turn finished normally */
        if (!app.quit_requested && !tui_is_running(&app) && app.queued_prompt.len > 0) {
            pthread_mutex_lock(&app.state_lock);
            bool was_cancelled = app.last_turn_was_cancelled;
            pthread_mutex_unlock(&app.state_lock);
            if (!was_cancelled && !app.approval_pending && app.modal_kind == MODAL_NONE) {
                char* next_p = strdup(app.queued_prompt.data);
                sb_clear(&app.queued_prompt);
                if (next_p && next_p[0]) {
                    tui_start_turn(&app, next_p);
                }
                free(next_p);
            }
        }

        if (app.dirty) {
            tui_render_frame(&app);
        }
    }

    pthread_mutex_lock(&app.state_lock);
    app.quit_requested = true;
    app.turn_cancel = true;
    pthread_cond_broadcast(&app.approval_cond);
    pthread_cond_broadcast(&app.user_input_cond);
    bool join_needed = app.turn_thread_valid;
    pthread_mutex_unlock(&app.state_lock);
    if (join_needed) {
        pthread_join(app.turn_thread, NULL);
    }
    tui_clip_shutdown(&app);
    tui_clip_image_shutdown(&app);

    g_wake_write_fd = -1;
    coding_hooks_run_session_end(app.workspace_root, app.session_id, "exit");
    coding_subagent_set_event_callback(NULL, NULL);
    coding_subagent_shutdown_all();
    tui_restore_terminal();

    if (app.wake_pipe[0] >= 0) {
        close(app.wake_pipe[0]);
        app.wake_pipe[0] = -1;
    }
    if (app.wake_pipe[1] >= 0) {
        close(app.wake_pipe[1]);
        app.wake_pipe[1] = -1;
    }
    for (size_t i = 0; i < app.entry_count; i++) {
        sb_free(&app.entries[i].text);
        sb_free(&app.entries[i].output);
    }
    free(app.entries);
    for (int i = 0; i < app.hist_count; i++) {
        free(app.input_hist[i]);
    }
    tui_clear_at_cache(&app);
    tui_clear_pasted_chunks(&app);
    sb_free(&app.paste_buf);
    free(app.session_start_hook_ctx);
    app.session_start_hook_ctx = NULL;
    sb_free(&app.input);
    sb_free(&app.hist_draft);
    sb_free(&app.active_prompt);
    sb_free(&app.active_display_prompt);
    sb_free(&app.last_failed_prompt);
    sb_free(&app.last_failed_display_prompt);
    sb_free(&app.active_shell_cmd);
    sb_free(&app.active_web_arg);
    sb_free(&app.queued_prompt);
    sb_free(&app.steer_prompt);
    sb_free(&app.ui_custom_input);
    sb_free(&app.active_asst_acc);
    sb_free(&app.feedback_input);
    sb_free(&app.modal_filter);
    free(app.modal_items);
    csilk_json_free(app.history);
    pico_undo_stack_free(&app.undo_stack);
    ai_approval_session_cache_free(&app.approval_cache);
    pthread_cond_destroy(&app.user_input_cond);
    pthread_cond_destroy(&app.approval_cond);
    pthread_mutex_destroy(&app.state_lock);
    return 0;
}
