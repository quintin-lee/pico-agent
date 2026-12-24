/**
 * @file loop_sync.c
 * @brief AI Runtime synchronous execution and callback adapter layer (ai_runtime_execute / ai_runtime_run_loop).
 */
#include "services/ai/runtime/loop.h"
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/memory/memory.h"
#include "services/ai/memory/summary.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char*  content;
    size_t len;
    size_t cap;
} exec_sync_collector_t;

static void
exec_sync_chunk(const char* chunk, void* udata)
{
    if (!chunk || !udata) {
        return;
    }
    exec_sync_collector_t* c = (exec_sync_collector_t*)udata;
    size_t                 clen = strlen(chunk);
    if (c->len + clen + 1 > c->cap) {
        size_t need = c->len + clen + 1;
        size_t ncap = (c->cap == 0) ? (need > 2048 ? need : 2048) : (c->cap * 2 + clen);
        char*  nbuf = (char*)realloc(c->content, ncap);
        if (nbuf) {
            if (c->cap == 0) {
                nbuf[0] = '\0';
            }
            c->content = nbuf;
            c->cap = ncap;
        }
    }
    if (c->content && c->len + clen + 1 <= c->cap) {
        memcpy(c->content + c->len, chunk, clen);
        c->len += clen;
        c->content[c->len] = '\0';
    }
}

typedef struct {
    exec_sync_collector_t*        coll;
    const ai_runtime_callbacks_t* extra;
    void*                         extra_udata;
} exec_extra_ctx_t;

static void
exec_extra_text(const char* chunk, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    exec_sync_chunk(chunk, e->coll);
    if (e->extra && e->extra->on_text_chunk) {
        e->extra->on_text_chunk(chunk, e->extra_udata);
    }
}

static void
exec_extra_thinking(const char* chunk, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_thinking_chunk) {
        e->extra->on_thinking_chunk(chunk, e->extra_udata);
    }
}

static void
exec_extra_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_tool_call) {
        e->extra->on_tool_call(id, name, args_json, e->extra_udata);
    }
}

static void
exec_extra_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_tool_result) {
        e->extra->on_tool_result(id, name, result_json, e->extra_udata);
    }
}

static void
exec_extra_error(const ai_runtime_status_t* status, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_error) {
        e->extra->on_error(status, e->extra_udata);
    }
}

static void
exec_extra_retry(int attempt, int max_retries, int delay_ms, const char* reason, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_retry) {
        e->extra->on_retry(attempt, max_retries, delay_ms, reason, e->extra_udata);
    }
}

static void
exec_extra_done(const ai_runtime_stats_t* stats, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_done) {
        e->extra->on_done(stats, e->extra_udata);
    }
}

static void
exec_extra_persisted(const char* role, int64_t message_id, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_message_persisted) {
        e->extra->on_message_persisted(role, message_id, e->extra_udata);
    }
}

static void
exec_extra_tool_output_chunk(const char* call_id,
                             const char* stream,
                             const char* chunk,
                             void*       udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_tool_output_chunk) {
        e->extra->on_tool_output_chunk(call_id, stream, chunk, e->extra_udata);
    }
}

static int
exec_extra_approval_request(const ai_approval_request_t* req,
                            ai_approval_decision_t*      out_decision,
                            char*                        out_feedback,
                            size_t                       feedback_cap,
                            void*                        udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_approval_request) {
        return e->extra->on_approval_request(
            req, out_decision, out_feedback, feedback_cap, e->extra_udata);
    }
    return -1;
}

static void
exec_extra_file_diff(const char* call_id, const char* path, const char* diff_text, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_file_diff) {
        e->extra->on_file_diff(call_id, path, diff_text, e->extra_udata);
    }
}

static void
exec_extra_plan_update(const char* call_id, const char* plan_json, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_plan_update) {
        e->extra->on_plan_update(call_id, plan_json, e->extra_udata);
    }
}

static int
exec_extra_user_input_request(const char* call_id,
                              const char* questions_json,
                              char*       out_answers_json,
                              size_t      answers_cap,
                              void*       udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_user_input_request) {
        return e->extra->on_user_input_request(
            call_id, questions_json, out_answers_json, answers_cap, e->extra_udata);
    }
    return -1;
}

static bool
exec_extra_steer_poll(char* out_msg, size_t cap, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_steer_poll) {
        return e->extra->on_steer_poll(out_msg, cap, e->extra_udata);
    }
    return false;
}

static void
exec_extra_compact(const char* trigger,
                   const char* strategy,
                   size_t      messages_compacted,
                   size_t      tokens_before,
                   size_t      tokens_after,
                   const char* summary,
                   void*       udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_compact) {
        e->extra->on_compact(trigger,
                             strategy,
                             messages_compacted,
                             tokens_before,
                             tokens_after,
                             summary,
                             e->extra_udata);
    }
}

static void
exec_extra_segment(int                       segment_completed,
                   int                       max_segments,
                   int                       segment_iterations,
                   int                       total_iterations,
                   const ai_runtime_stats_t* stats,
                   void*                     udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_segment) {
        e->extra->on_segment(segment_completed,
                             max_segments,
                             segment_iterations,
                             total_iterations,
                             stats,
                             e->extra_udata);
    }
}

ai_runtime_result_t
ai_runtime_execute_with_callbacks(csilk_db_pool_t*              pool,
                                  ai_runtime_context_t*         ctx,
                                  const ai_runtime_callbacks_t* extra_cbs,
                                  void*                         extra_udata,
                                  ai_trace_t**                  out_trace)
{
    ai_runtime_result_t   res = {0};
    exec_sync_collector_t coll = {0};
    exec_extra_ctx_t      wrapper = {&coll, extra_cbs, extra_udata};

    ai_runtime_callbacks_t cbs = {
        .on_text_chunk = exec_extra_text,
        .on_thinking_chunk = exec_extra_thinking,
        .on_tool_call = exec_extra_tool_call,
        .on_tool_result = exec_extra_tool_result,
        .on_error = exec_extra_error,
        .on_retry = exec_extra_retry,
        .on_done = exec_extra_done,
        .on_message_persisted = exec_extra_persisted,
        .on_tool_output_chunk = (extra_cbs && extra_cbs->on_tool_output_chunk)
                                    ? exec_extra_tool_output_chunk
                                    : NULL,
        .on_approval_request = (extra_cbs && extra_cbs->on_approval_request)
                                   ? exec_extra_approval_request
                                   : NULL,
        .on_file_diff = (extra_cbs && extra_cbs->on_file_diff) ? exec_extra_file_diff : NULL,
        .on_plan_update = (extra_cbs && extra_cbs->on_plan_update) ? exec_extra_plan_update : NULL,
        .on_user_input_request = (extra_cbs && extra_cbs->on_user_input_request)
                                     ? exec_extra_user_input_request
                                     : NULL,
        .on_steer_poll = (extra_cbs && extra_cbs->on_steer_poll) ? exec_extra_steer_poll : NULL,
        .on_compact = (extra_cbs && extra_cbs->on_compact) ? exec_extra_compact : NULL,
        .on_segment = (extra_cbs && extra_cbs->on_segment) ? exec_extra_segment : NULL,
    };

    ai_trace_t* pre_created = NULL;
    if (out_trace && ctx && !ctx->trace) {
        pre_created = ai_trace_create(ctx->user_id, ctx->session_id);
        if (pre_created) {
            ctx->trace = pre_created;
        }
    }

    res.status = ai_runtime_execute_stream(pool, ctx, &cbs, &wrapper);
    res.stats = ctx ? ctx->stats : (ai_runtime_stats_t){0};
    if (res.status.code == AI_RUNTIME_ERR_OK) {
        res.final_content = coll.content;
    } else {
        if (coll.content) {
            free(coll.content);
        }
        res.final_content = NULL;
    }

    if (out_trace) {
        if (pre_created) {
            *out_trace = pre_created;
            ctx->trace = NULL;
        } else if (ctx) {
            *out_trace = ctx->trace;
        }
    }

    return res;
}

ai_runtime_result_t
ai_runtime_execute(csilk_db_pool_t* pool, ai_runtime_context_t* ctx, ai_trace_t** out_trace)
{
    return ai_runtime_execute_with_callbacks(pool, ctx, NULL, NULL, out_trace);
}

/* -------------------------------------------------------------------------- */
/* Legacy-signature compatibility entry                                                               */
/* -------------------------------------------------------------------------- */

char*
ai_runtime_run_loop(csilk_db_pool_t* pool, const ai_loop_options_t* opts, ai_trace_t* trace)
{
    if (!opts || opts->user_id <= 0) {
        return NULL;
    }

    ai_runtime_context_t ctx;
    ai_runtime_context_init(&ctx);
    ctx.user_id = opts->user_id;
    ctx.session_id = opts->session_id;
    if (opts->provider_id) {
        strncpy(ctx.provider_id, opts->provider_id, sizeof(ctx.provider_id) - 1);
    }
    if (opts->model_name) {
        strncpy(ctx.model_name, opts->model_name, sizeof(ctx.model_name) - 1);
    }
    if (opts->max_turns > 0) {
        ctx.limits.max_iterations = opts->max_turns;
    }
    ctx.trace = trace;

    ai_config_t*  cfg = ai_config_acquire();
    csilk_json_t* hist =
        (pool && opts->session_id > 0) ? mf_ai_message_recent(pool, opts->session_id, 20) : NULL;
    if (pool && opts->session_id > 0) {
        ai_summary_flush_pending(pool, opts->session_id);
    }
    char* summary =
        (pool && opts->session_id > 0) ? mf_ai_summary_get(pool, opts->session_id) : NULL;
    csilk_json_free(ctx.messages);
    ctx.messages = ai_memory_build_messages(
        cfg ? cfg->system_prompt : NULL, hist, opts->user_prompt, 20, summary);
    ai_config_release(cfg);
    free(summary);
    if (hist) {
        csilk_json_free(hist);
    }

    ai_runtime_result_t res = ai_runtime_execute(pool, &ctx, NULL);
    ai_runtime_context_free(&ctx);

    return res.final_content;
}
