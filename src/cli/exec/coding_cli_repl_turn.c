#include "cli/exec/coding_cli_repl_priv.h"

#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/hooks/coding_hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void
coding_cli_repl_priv_run_turn(coding_cli_repl_priv_state_t* st,
                              const char*                   prompt_to_run,
                              bool                          is_retry_cmd)
{
    int ac_pct = coding_compact_resolve_threshold_pct(st->cfg->auto_compact_pct);
    if (ac_pct > 0 && st->history && csilk_json_array_size(st->history) > 4) {
        int    eff_cw = coding_compact_resolve_context_window_for_model(
            st->cfg->context_window, st->cur_model);
        size_t est_tok = coding_compact_estimate_history_tokens(st->history);
        size_t eff_tok = coding_compact_effective_context_tokens(est_tok, st->last_prompt_tokens);
        if ((int)((eff_tok * 100) / (size_t)eff_cw) >= ac_pct) {
            char touched[2048] = {0};
            pico_undo_format_touched_files(&st->undo_stack, touched, sizeof(touched));
            coding_compact_options_t copts;
            coding_compact_options_init(&copts);
            copts.trigger = CODING_COMPACT_TRIGGER_AUTO;
            copts.provider = st->cur_provider;
            copts.model = st->cur_model;
            copts.workspace_root = st->ws_real;
            copts.session_id = st->session_id;
            copts.modified_files_summary = touched;
            copts.context_window = st->cfg->context_window;
            copts.auto_compact_pct = ac_pct;
            copts.keep_min_messages = 4;
            copts.allow_llm = true;
            copts.run_hooks = true;
            coding_compact_result_t cres;
            if (coding_compact_history(&st->history, &copts, &cres) == 0 && cres.compacted) {
                st->last_prompt_tokens = 0;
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
    ai_runtime_stats_t rstats;
    memset(&rstats, 0, sizeof(rstats));
    g_cli_verbose = st->opts->verbose;
    snprintf(g_cli_thread_id, sizeof(g_cli_thread_id), "%s", st->session_id);
    int trc = coding_cli_run_single_turn(st->ws_real,
                                         st->opts->extra_writable_dirs,
                                         st->opts->extra_writable_dir_count,
                                         st->cur_sandbox,
                                         st->cur_approval,
                                         st->cur_provider,
                                         st->cur_model,
                                         st->cur_effort,
                                         st->opts->max_turns,
                                         st->cfg,
                                         st->cur_thinking,
                                         st->opts->enable_web_search,
                                         NULL,
                                         0,
                                         false,
                                         &st->cache,
                                         &st->undo_stack,
                                         &st->history,
                                         prompt_to_run,
                                         true,
                                         &rstats,
                                         NULL);
    if (trc == 0) {
        free(st->last_failed_prompt);
        st->last_failed_prompt = NULL;
    } else {
        if (!is_retry_cmd) {
            free(st->last_failed_prompt);
            st->last_failed_prompt = strdup(prompt_to_run);
        }
        printf("Tip: run /retry to retry the failed request.\n");
    }
    st->total_tokens += rstats.total_tokens;
    if (rstats.last_prompt_tokens > 0) {
        st->last_prompt_tokens = rstats.last_prompt_tokens;
    }
    st->total_tool_calls += rstats.tool_calls_count;
    st->total_cost += rstats.total_cost;
    coding_hooks_run_stop(
        st->ws_real, st->session_id, trc == 0 ? "ok" : "error", rstats.total_tokens, "");
    coding_hooks_run_notification(st->ws_real,
                                  st->session_id,
                                  trc == 0 ? "turn_complete" : "turn_error",
                                  "repl",
                                  trc == 0 ? "Turn completed" : "Turn failed");
    if (st->cfg->notify_cmd[0]) {
        pico_cli_fire_notify(st->cfg->notify_cmd,
                             st->session_id,
                             st->ws_real,
                             trc == 0 ? "ok" : "error",
                             rstats.total_tokens,
                             "",
                             false);
    }
    if (!st->opts->ephemeral) {
        coding_cli_plain_save_session(st->session_id,
                                      st->ws_real,
                                      st->cur_provider,
                                      st->cur_model,
                                      st->cur_sandbox,
                                      st->cur_approval,
                                      st->total_tokens,
                                      st->total_cost,
                                      st->history);
    }
}
