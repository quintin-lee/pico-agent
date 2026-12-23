#include "services/ai/workflow/executor.h"
#include "services/ai/ai_service.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "common/db.h"
#include "common/sse.h"
#include "services/ai/runtime/fast_json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
exec_get_datetime_str(char* out, size_t sz)
{
    time_t    now = time(NULL);
    struct tm tm_buf;
    localtime_r(&now, &tm_buf);
    snprintf(out,
             sz,
             "%04d-%02d-%02d %02d:%02d:%02d",
             tm_buf.tm_year + 1900,
             tm_buf.tm_mon + 1,
             tm_buf.tm_mday,
             tm_buf.tm_hour,
             tm_buf.tm_min,
             tm_buf.tm_sec);
}

static void
exec_get_current_month_str(char* out, size_t sz)
{
    time_t    now = time(NULL);
    struct tm tm_buf;
    localtime_r(&now, &tm_buf);
    snprintf(out, sz, "%04d-%02d", tm_buf.tm_year + 1900, tm_buf.tm_mon + 1);
}

static void
exec_saga_compensate(csilk_ctx_t*               c,
                     csilk_db_pool_t*           pool,
                     int64_t                    user_id,
                     const ai_workflow_graph_t* graph,
                     const int*                 succeeded_steps,
                     int                        succeeded_count,
                     const csilk_json_t*        ctx_obj)
{
    size_t slen = 0;
    for (int s = succeeded_count - 1; s >= 0; s--) {
        int                       prev_idx = succeeded_steps[s];
        const ai_workflow_node_t* prev_node = &graph->nodes[prev_idx];
        if (prev_node->compensate) {
            prev_node->compensate(pool, user_id, ctx_obj);
            csilk_json_t* ev_comp = csilk_json_object();
            csilk_json_add_number(ev_comp, "step_index", (double)prev_idx);
            csilk_json_add_string(ev_comp, "step_id", prev_node->node_id ? prev_node->node_id : "");
            csilk_json_add_string(ev_comp, "title", prev_node->title ? prev_node->title : "");
            csilk_json_add_string(ev_comp, "status", "compensated");
            char* str_comp = csilk_json_serialize(ev_comp, &slen);
            csilk_json_free(ev_comp);
            mf_sse_send(c, "step_compensated", str_comp ? str_comp : "{}");
            free(str_comp);
        }
    }
}

int
ai_workflow_execute_stream(csilk_ctx_t* c, const ai_workflow_graph_t* graph, ai_wf_context_t* ctx)
{
    if (!c || !graph || !ctx || ctx->user_id <= 0) {
        return -1;
    }

    csilk_db_pool_t*    pool = ctx->pool;
    int64_t             user_id = ctx->user_id;
    int64_t             session_id = ctx->session_id;
    const csilk_json_t* params = ctx->params;
    volatile bool*      cancel_token = ctx->cancel_token;
    bool                cancelled = false;

    int succeeded_steps[AI_WF_MAX_STEPS];
    int succeeded_count = 0;

    if (session_id <= 0 && pool) {
        session_id = mf_ai_session_insert(pool, user_id, graph->title, "workflow-agent", "system");
        ctx->session_id = session_id;
    } else if (session_id > 0 && pool) {
        csilk_json_t* sess = mf_ai_session_get(pool, user_id, session_id);
        if (!sess) {
            return -1;
        }
        csilk_json_free(sess);
    }

    char exec_time_str[64];
    exec_get_datetime_str(exec_time_str, sizeof(exec_time_str));
    time_t exec_ts = time(NULL);

    mf_sse_init(c);

    /* 1. workflow_start event */
    csilk_json_t* ev_start = csilk_json_object();
    csilk_json_add_string(ev_start, "workflow_id", graph->id);
    csilk_json_add_string(ev_start, "title", graph->title);
    csilk_json_add_number(ev_start, "total_steps", (double)graph->node_count);
    csilk_json_add_number(ev_start, "session_id", (double)session_id);
    csilk_json_add_string(ev_start, "execution_time", exec_time_str);
    csilk_json_add_number(ev_start, "execution_timestamp", (double)exec_ts);
    size_t slen = 0;
    char*  str_start = csilk_json_serialize(ev_start, &slen);
    csilk_json_free(ev_start);
    mf_sse_send(c, "workflow_start", str_start ? str_start : "{}");
    free(str_start);

    /* Cumulative context across steps */
    csilk_json_t* ctx_obj = csilk_json_object();
    csilk_json_add_string(ctx_obj, "execution_time", exec_time_str);
    csilk_json_add_number(ctx_obj, "execution_timestamp", (double)exec_ts);
    {
        char cur_month_tmp[32];
        exec_get_current_month_str(cur_month_tmp, sizeof(cur_month_tmp));
        csilk_json_add_string(ctx_obj, "current_month", cur_month_tmp);
    }

    for (int i = 0; i < graph->node_count; i++) {
        /* Cooperative cancellation: client disconnect (cancel_token set) or previous SSE write failure -> stop
         * immediately; completed deterministic step results remain in shared_state, wrapped up with workflow_cancelled event */
        if (cancel_token && *cancel_token) {
            cancelled = true;
        } else if (i > 0) {
            /* The send result of the previous step_complete was not recorded, so be conservative: token-driven cancellation only */
        }
        if (cancelled) {
            CSILK_LOG_I("workflow %s cancelled at step %d (client disconnect)", graph->id, i);
            mf_sse_send(c, "workflow_cancelled", "{\"reason\":\"client_cancelled\"}");
            break;
        }
        const ai_workflow_node_t* node = &graph->nodes[i];

        /* Precondition: if not met, skip the current step */
        if (node->condition && !node->condition(pool, user_id, ctx_obj)) {
            csilk_json_t* ev_skip = csilk_json_object();
            csilk_json_add_number(ev_skip, "step_index", (double)i);
            csilk_json_add_string(ev_skip, "step_id", node->node_id ? node->node_id : "");
            csilk_json_add_string(ev_skip, "title", node->title ? node->title : "");
            csilk_json_add_string(ev_skip, "reason", "condition_not_met");
            char* str_skip = csilk_json_serialize(ev_skip, &slen);
            csilk_json_free(ev_skip);
            mf_sse_send(c, "step_skipped", str_skip ? str_skip : "{}");
            free(str_skip);
            continue;
        }

        char step_time_str[64];
        exec_get_datetime_str(step_time_str, sizeof(step_time_str));

        /* step_start event */
        csilk_json_t* ev_st_start = csilk_json_object();
        csilk_json_add_number(ev_st_start, "step_index", (double)i);
        csilk_json_add_string(ev_st_start, "step_id", node->node_id);
        csilk_json_add_string(ev_st_start, "title", node->title);
        csilk_json_add_string(ev_st_start, "step_time", step_time_str);
        csilk_json_add_number(ev_st_start, "step_timestamp", (double)time(NULL));
        char* str_st_start = csilk_json_serialize(ev_st_start, &slen);
        csilk_json_free(ev_st_start);
        if (mf_sse_send(c, "step_start", str_st_start ? str_st_start : "{}") < 0 && cancel_token) {
            cancelled = true;
            *cancel_token = true;
            free(str_st_start);
            mf_sse_send(c, "workflow_cancelled", "{\"reason\":\"client_cancelled\"}");
            break;
        }
        free(str_st_start);

        char summary_buf[256] = {0};

        if (i == graph->node_count - 1) {
            char* cur_ctx_str = csilk_json_serialize(ctx_obj, &slen);
            int stream_rc = ai_service_stream_report_ex(c,
                                                        user_id,
                                                        session_id,
                                                        graph->title,
                                                        cur_ctx_str,
                                                        ctx->user_prompt,
                                                        ctx->privacy_mode,
                                                        cancel_token);

            /*
             * stream_rc contract:
             *   0  = unconfigured fallback available -> execute template report fallback (legacy behavior)
             *   1  = model streaming report succeeded -> skip template fallback, model already persisted to DB
             *  -1  = error or cancellation after streaming started -> must not append a second template report / DB double-write
             */
            if (stream_rc == 0) {
                int   max_attempts = (node->max_retries > 0) ? (node->max_retries + 1) : 1;
                char* step_out = NULL;
                for (int attempt = 0; attempt < max_attempts; attempt++) {
                    if (attempt > 0) {
                        unsigned long sleep_us = 50000UL * (1UL << (attempt - 1));
                        if (sleep_us > 1000000UL) {
                            sleep_us = 1000000UL;
                        }
                        struct timespec req = {.tv_sec = (time_t)(sleep_us / 1000000UL),
                                               .tv_nsec = (long)((sleep_us % 1000000UL) * 1000UL)};
                        nanosleep(&req, NULL);
                    }
                    step_out = node->execute(pool, user_id, params, cur_ctx_str);
                    if (step_out && step_out[0]) {
                        break;
                    }
                    if (step_out) {
                        free(step_out);
                        step_out = NULL;
                    }
                }

                if (!step_out || !step_out[0]) {
                    if (step_out) {
                        free(step_out);
                    }
                    free(cur_ctx_str);
                    exec_saga_compensate(
                        c, pool, user_id, graph, succeeded_steps, succeeded_count, ctx_obj);
                    csilk_json_t* ev_err = csilk_json_object();
                    csilk_json_add_string(ev_err, "type", "error");
                    csilk_json_add_number(ev_err, "step_index", (double)i);
                    csilk_json_add_string(ev_err, "step_id", node->node_id ? node->node_id : "");
                    csilk_json_add_string(ev_err, "message", "Terminal node execution failed");
                    csilk_json_add_string(ev_err, "error", "Terminal node execution failed");
                    char* err_str = csilk_json_serialize(ev_err, &slen);
                    csilk_json_free(ev_err);
                    mf_sse_send(c, "error", err_str ? err_str : "{}");
                    free(err_str);
                    mf_sse_end(c);
                    csilk_json_free(ctx_obj);
                    return -1;
                }

                size_t rlen = strlen(step_out);
                size_t offset = 0;
                size_t chunk_sz = 64;
                while (offset < rlen) {
                    if (cancel_token && *cancel_token) {
                        cancelled = true;
                        break;
                    }
                    size_t take = (offset + chunk_sz < rlen) ? chunk_sz : (rlen - offset);
                    if (offset + take < rlen) {
                        size_t adj = take;
                        while (adj > 0 && (((unsigned char)step_out[offset + adj]) & 0xC0) == 0x80) {
                            adj--;
                        }
                        if (adj > 0) {
                            take = adj;
                        }
                    }
                    char chunk[128];
                    memcpy(chunk, step_out + offset, take);
                    chunk[take] = '\0';
                    offset += take;

                    char sse_payload[512];
                    int  w = snprintf(sse_payload, sizeof(sse_payload), "{\"content\":\"");
                    if (w > 0 && (size_t)w < sizeof(sse_payload)) {
                        int el = ai_json_escape_fast(
                            chunk, take, sse_payload + w, sizeof(sse_payload) - w - 8);
                        if (el >= 0) {
                            w += el;
                            snprintf(sse_payload + w, sizeof(sse_payload) - w, "\"}");
                            if (mf_sse_send(c, "delta", sse_payload) < 0 && cancel_token) {
                                cancelled = true;
                                *cancel_token = true;
                                break;
                            }
                        }
                    }
                }

                if (pool && session_id > 0) {
                    int64_t amid = mf_ai_message_insert(
                        pool, session_id, "assistant", step_out, "workflow-agent", NULL, NULL);
                    if (amid > 0) {
                        char amid_buf[48];
                        snprintf(amid_buf, sizeof(amid_buf), "{\"id\":\"%lld\"}", (long long)amid);
                        mf_sse_send(c, "assistant_message_id", amid_buf);
                    }
                }
                free(step_out);
                snprintf(summary_buf, sizeof(summary_buf), "Report and charts rendered");
            } else if (stream_rc == 1) {
                /* Model streaming report succeeded: skip template fallback to avoid DB double-write */
                snprintf(summary_buf, sizeof(summary_buf), "AI LLM completed deep analysis and chart generation");
            } else {
                /* stream_rc == -1: error or cancellation after streaming started; must not append a second template report */
                snprintf(summary_buf, sizeof(summary_buf), "AI LLM execution error terminated");
                exec_saga_compensate(
                    c, pool, user_id, graph, succeeded_steps, succeeded_count, ctx_obj);
                csilk_json_t* ev_err = csilk_json_object();
                csilk_json_add_string(ev_err, "type", "error");
                csilk_json_add_number(ev_err, "step_index", (double)i);
                csilk_json_add_string(ev_err, "step_id", node->node_id ? node->node_id : "");
                csilk_json_add_string(ev_err, "message", "AI stream report failed or cancelled");
                csilk_json_add_string(ev_err, "error", "AI stream report failed or cancelled");
                char* err_str = csilk_json_serialize(ev_err, &slen);
                csilk_json_free(ev_err);
                mf_sse_send(c, "error", err_str ? err_str : "{}");
                free(err_str);
                free(cur_ctx_str);
                mf_sse_end(c);
                csilk_json_free(ctx_obj);
                return -1;
            }
            free(cur_ctx_str);
            succeeded_steps[succeeded_count++] = i;
        } else {
            int           max_attempts = (node->max_retries > 0) ? (node->max_retries + 1) : 1;
            char*         step_out = NULL;
            csilk_json_t* parsed_out = NULL;
            for (int attempt = 0; attempt < max_attempts; attempt++) {
                if (attempt > 0) {
                    unsigned long sleep_us = 50000UL * (1UL << (attempt - 1));
                    if (sleep_us > 1000000UL) {
                        sleep_us = 1000000UL;
                    }
                    struct timespec req = {.tv_sec = (time_t)(sleep_us / 1000000UL),
                                           .tv_nsec = (long)((sleep_us % 1000000UL) * 1000UL)};
                    nanosleep(&req, NULL);
                }
                char* cur_ctx_str = csilk_json_serialize(ctx_obj, &slen);
                step_out = node->execute(pool, user_id, params, cur_ctx_str);
                free(cur_ctx_str);

                if (step_out) {
                    parsed_out = csilk_json_parse(step_out);
                    if (parsed_out) {
                        break;
                    }
                    free(step_out);
                    step_out = NULL;
                }
            }

            if (!step_out || !parsed_out) {
                if (step_out) {
                    free(step_out);
                }
                exec_saga_compensate(
                    c, pool, user_id, graph, succeeded_steps, succeeded_count, ctx_obj);
                csilk_json_t* ev_err = csilk_json_object();
                csilk_json_add_string(ev_err, "type", "error");
                csilk_json_add_number(ev_err, "step_index", (double)i);
                csilk_json_add_string(ev_err, "step_id", node->node_id ? node->node_id : "");
                const char* emsg =
                    !step_out ? "Node execution failed" : "Malformed JSON returned by node";
                csilk_json_add_string(ev_err, "message", emsg);
                csilk_json_add_string(ev_err, "error", emsg);
                char* err_str = csilk_json_serialize(ev_err, &slen);
                csilk_json_free(ev_err);
                mf_sse_send(c, "error", err_str ? err_str : "{}");
                free(err_str);
                mf_sse_end(c);
                csilk_json_free(ctx_obj);
                return -1;
            }

            snprintf(summary_buf, sizeof(summary_buf), "Completed data computation and analysis");
            csilk_json_add_object(ctx_obj, node->node_id, parsed_out);
            free(step_out);
            succeeded_steps[succeeded_count++] = i;
        }

        /* step_progress event */
        double        progress = (double)(i + 1) / (double)graph->node_count;
        csilk_json_t* ev_prog = csilk_json_object();
        csilk_json_add_number(ev_prog, "step_index", (double)i);
        csilk_json_add_number(ev_prog, "progress", progress);
        char* str_prog = csilk_json_serialize(ev_prog, &slen);
        csilk_json_free(ev_prog);
        mf_sse_send(c, "step_progress", str_prog ? str_prog : "{}");
        free(str_prog);

        /* step_complete event */
        char step_fin_time_str[64];
        exec_get_datetime_str(step_fin_time_str, sizeof(step_fin_time_str));
        csilk_json_t* ev_st_cmp = csilk_json_object();
        csilk_json_add_number(ev_st_cmp, "step_index", (double)i);
        csilk_json_add_string(ev_st_cmp, "step_id", node->node_id);
        csilk_json_add_string(ev_st_cmp, "summary", summary_buf[0] ? summary_buf : "Step execution completed");
        csilk_json_add_string(ev_st_cmp, "step_time", step_fin_time_str);
        csilk_json_add_number(ev_st_cmp, "step_timestamp", (double)time(NULL));
        char* str_st_cmp = csilk_json_serialize(ev_st_cmp, &slen);
        csilk_json_free(ev_st_cmp);
        mf_sse_send(c, "step_complete", str_st_cmp ? str_st_cmp : "{}");
        free(str_st_cmp);
    }

    /* workflow_complete event (completion event sent only on non-cancelled wrap-up) */
    if (!cancelled) {
        char fin_time_str[64];
        exec_get_datetime_str(fin_time_str, sizeof(fin_time_str));
        csilk_json_t* ev_cmp = csilk_json_object();
        csilk_json_add_string(ev_cmp, "workflow_id", graph->id);
        csilk_json_add_number(ev_cmp, "total_steps", (double)graph->node_count);
        csilk_json_add_string(ev_cmp, "finish_time", fin_time_str);
        csilk_json_add_number(ev_cmp, "finish_timestamp", (double)time(NULL));
        char* str_cmp = csilk_json_serialize(ev_cmp, &slen);
        csilk_json_free(ev_cmp);
        mf_sse_send(c, "workflow_complete", str_cmp ? str_cmp : "{}");
        free(str_cmp);
    }

    mf_sse_end(c);
    csilk_json_free(ctx_obj);
    return 0;
}
