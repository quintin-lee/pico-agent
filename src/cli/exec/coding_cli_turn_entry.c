#include "services/ai/coding/tools/coding_tools.h"
#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config.h"
#include "cli/config/coding_config_runtime.h"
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
#include "services/ai/coding/context/coding_user_wrap.h"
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
coding_cli_run_single_turn(const char*                  workspace_root,
                const char* const*           extra_writable_dirs,
                size_t                       extra_writable_dir_count,
                ai_sandbox_mode_t            sandbox,
                ai_approval_policy_t         approval,
                const char*                  provider,
                const char*                  model,
                const char*                  reasoning_effort,
                int                          max_turns,
                const pico_coding_config_t*  task_cfg,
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
    /* user-wrap.md template wrapping: applies to the REAL user prompt only,
     * after prompt/@mention/skill expansion (JeikCode UserWrapHook: last real
     * user message only). */
    {
        char* wrapped = coding_user_wrap_apply(workspace_root, expanded_prompt);
        if (wrapped) {
            free(expanded_prompt);
            expanded_prompt = wrapped;
        }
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
        pico_coding_config_t        local_cfg;
        const pico_coding_config_t* scfg = task_cfg;
        if (!scfg) {
            pico_coding_config_load(workspace_root, NULL, &local_cfg);
            scfg = &local_cfg;
        }
        rctx.context_window = coding_compact_resolve_context_window_for_model(
            scfg->context_window, (model && model[0]) ? model : scfg->model);
        rctx.auto_compact_pct = scfg->auto_compact_pct;
        if (g_cli_thread_id[0]) {
            snprintf(rctx.compact_session_id, sizeof(rctx.compact_session_id), "%s", g_cli_thread_id);
        }
        if (scfg->has_subagents_enabled && !scfg->subagents_enabled) {
            snprintf(rctx.disallowed_tools,
                     sizeof(rctx.disallowed_tools),
                     "delegate_task,spawn_agent,send_to_agent,send_input,wait_agent,wait,list_agents,close_agent,resume_agent,spawn_agents_on_csv");
        }
        if (scfg->has_memories_enabled && !scfg->memories_enabled) {
            size_t dl = strlen(rctx.disallowed_tools);
            snprintf(rctx.disallowed_tools + dl,
                     sizeof(rctx.disallowed_tools) - dl,
                     "%ssave_memory,list_memories,forget_memory",
                     dl > 0 ? "," : "");
        }
        if (scfg->has_subagent_auto_mode) {
            snprintf(rctx.subagent_auto_mode,
                     sizeof(rctx.subagent_auto_mode),
                     "%s",
                     scfg->subagent_auto_mode);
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
    pico_coding_config_apply_runtime_limits(&rctx, max_turns, task_cfg);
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
    coding_context_get_verbosity(rctx.model_verbosity, sizeof(rctx.model_verbosity));
    coding_context_get_model_wire_opts(rctx.service_tier,
                                       sizeof(rctx.service_tier),
                                       rctx.reasoning_summary,
                                       sizeof(rctx.reasoning_summary));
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
        .show_thinking = enable_thinking,
        .interactive_tty = interactive_tty,
        .had_patch_success = false,
        .workspace_root = workspace_root,
        .undo_stack = undo_stack,
        .max_segments = pico_coding_effective_max_segments(task_cfg),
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
        .on_segment = cli_on_segment,
    };

    g_cli_cancel = false;
    ai_runtime_status_t status = ai_runtime_execute_stream(NULL, &rctx, &cbs, &st);

    if (undo_stack) {
        if (st.had_patch_success) {
            pico_undo_mark_mutation(undo_stack);
        }
        pico_undo_commit_turn(undo_stack);
    }

    if (rctx.compacted_history &&
        (status.code == AI_RUNTIME_ERR_OK || (st.accumulated && st.accumulated[0]))) {
        csilk_json_free(*history_ptr);
        *history_ptr = rctx.compacted_history;
        history = *history_ptr;
        rctx.compacted_history = NULL;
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
        coding_cli_pop_trailing_user_msg(history_ptr);
    }

    if (out_stats) {
        *out_stats = rctx.stats;
    }

    free(st.accumulated);
    free(st.thinking_acc);
    ai_runtime_context_free(&rctx);
    return (status.code == AI_RUNTIME_ERR_OK) ? 0 : 1;
}
