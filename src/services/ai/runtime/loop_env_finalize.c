/**
 * @file loop_env_finalize.c
 * @brief AI Runtime terminal-phase helpers split out of loop_env.c: message
 *        persistence, trace settlement and the final done/error notification.
 *        (Environment setup/cleanup and streaming bridge callbacks remain in
 *        loop_env.c to keep both translation units under the split threshold.)
 */
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/trace/otel.h"
#include "services/ai/tools/tool_helpers.h"
#include "domain/ai/rules.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "infrastructure/repositories/ai_trace_repo_impl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* Message persistence                                                                   */
/* -------------------------------------------------------------------------- */

void
loop_persist_assistant_message(csilk_db_pool_t*              pool,
                               int64_t                       session_id,
                               const char*                   model,
                               const char*                   content,
                               const char*                   thinking,
                               csilk_json_t*                 tc_record,
                               const char*                   memory_refs_json,
                               const ai_runtime_callbacks_t* cbs,
                               void*                         user_data)
{
    if (!pool || session_id <= 0) {
        return;
    }
    if ((!content || !content[0]) && (!thinking || !thinking[0])) {
        return;
    }
    char*       sanitized = (content && content[0]) ? ai_strip_markdown_images(content) : NULL;
    const char* final_content = sanitized ? sanitized : (content ? content : "");
    size_t      tcj_len = 0;
    char*       tcj_str =
        csilk_json_array_size(tc_record) > 0 ? csilk_json_serialize(tc_record, &tcj_len) : NULL;
    int64_t persisted_id = mf_ai_message_insert_ex(
        pool, session_id, "assistant", final_content, model, thinking, tcj_str, memory_refs_json);
    if (persisted_id > 0 && cbs && cbs->on_message_persisted) {
        cbs->on_message_persisted("assistant", persisted_id, user_data);
    }
    free(sanitized);
    free(tcj_str);
}

/* -------------------------------------------------------------------------- */
/* Trace settlement                                                                   */
/* -------------------------------------------------------------------------- */

void
loop_finalize_trace(ai_trace_t*               trace,
                    int                       auto_created_trace,
                    csilk_db_pool_t*          pool,
                    double                    eff_price_in,
                    double                    eff_price_out,
                    int64_t                   prompt_tokens,
                    int64_t                   completion_tokens,
                    const ai_runtime_stats_t* stats,
                    ai_runtime_status_t*      status)
{
    if (!trace) {
        return;
    }
    ai_trace_set_price(trace, eff_price_in, eff_price_out);
    ai_trace_calculate_tokens_and_cost(trace, prompt_tokens, completion_tokens);
    if (stats) {
        trace->cached_tokens = stats->cached_tokens;
        trace->reasoning_tokens = stats->reasoning_tokens;
        if (stats->finish_reason[0]) {
            snprintf(trace->finish_reason, sizeof(trace->finish_reason), "%s", stats->finish_reason);
        }
        if (stats->total_cost > 0.0) {
            trace->cost_usd = stats->total_cost;
        }
    }
    if (status && status->code != AI_RUNTIME_ERR_OK) {
        char err_full[768];
        if (status->detail[0] && strcmp(status->detail, status->message) != 0) {
            snprintf(err_full, sizeof(err_full), "%s: %s", status->message, status->detail);
        } else {
            snprintf(err_full, sizeof(err_full), "%s", status->message);
        }
        ai_trace_finish(trace, "error", err_full);
    } else {
        ai_trace_finish(trace, "ok", NULL);
    }
    if (pool) {
        mf_ai_trace_save(pool, trace);
    }
    ai_otel_export_trace(trace);
    if (auto_created_trace == 1) {
        ai_trace_destroy(trace);
    }
}

/* -------------------------------------------------------------------------- */
/* Terminal notification                                                                     */
/* -------------------------------------------------------------------------- */

void
loop_notify_final_status(const ai_runtime_status_t*    status,
                         const ai_runtime_stats_t*     stats,
                         const ai_runtime_callbacks_t* cbs,
                         void*                         user_data)
{
    if (status->code == AI_RUNTIME_ERR_OK) {
        if (cbs && cbs->on_done) {
            cbs->on_done(stats, user_data);
        }
    } else {
        if (cbs && cbs->on_error) {
            cbs->on_error(status, user_data);
        }
    }
}