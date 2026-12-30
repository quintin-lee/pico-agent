/**
 * @file usecases_trace.c
 * @brief Workflow-definition listing and AI trace observability use cases
 *        (list / stats / single-trace detail). Extracted from usecases.c
 *        (file-size split): session and message use cases remain in the parent TU.
 */
#include "application/ai/usecases.h"
#include "infrastructure/repositories/ai_trace_repo_impl.h"
#include "services/ai/workflow/ai_workflow_service.h"
#include "common/db.h"
#include "csilk/csilk.h"
#include <stdio.h>
#include <string.h>

int
ai_usecase_workflows_list(csilk_json_t** out_data, ai_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!out_data) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid parameter");
        return -1;
    }

    csilk_json_t* list = ai_workflow_get_definitions_json();
    *out_data = list;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_trace_list(csilk_db_pool_t*                pool,
                      int64_t              user_id,
                      int64_t              page,
                      int64_t              page_size,
                      const char*          provider,
                      const char*          model,
                      csilk_json_t**       out_data,
                      int64_t*             out_total,
                      ai_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || user_id <= 0 || !out_data || !out_total) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Unauthorized");
        return -1;
    }

    int64_t       total = 0;
    csilk_json_t* list =
        mf_ai_trace_list(pool, user_id, page, page_size, provider, model, &total);
    if (!list) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to query traces");
        return -1;
    }

    *out_data = list;
    *out_total = total;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_trace_stats(csilk_db_pool_t*                pool,
                       int64_t              user_id,
                       csilk_json_t**       out_data,
                       ai_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || user_id <= 0 || !out_data) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Unauthorized");
        return -1;
    }

    csilk_json_t* r = mf_ai_trace_stats(pool, user_id);
    if (!r) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to query statistics");
        return -1;
    }

    csilk_json_t* stats = csilk_json_array_get(r, 0);
    csilk_json_t* out = csilk_json_object();
    csilk_json_add_number(out, "total_traces", db_get_int(stats, "total_traces"));
    csilk_json_add_number(out, "total_tokens", db_get_int(stats, "total_tokens"));
    csilk_json_add_number(out, "avg_latency_ms", db_get_num(stats, "avg_latency_ms"));
    csilk_json_add_number(out, "avg_first_token_ms", db_get_num(stats, "avg_first_token_ms"));
    /* Fields already aggregated by the repo but previously dropped: both the frontend stats card and type definitions expect them */
    csilk_json_add_number(out, "avg_tokens_per_sec", db_get_num(stats, "avg_tokens_per_sec"));
    csilk_json_add_number(out, "total_cost_usd", db_get_num(stats, "total_cost_usd"));
    csilk_json_free(r);

    *out_data = out;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_trace_get(
    csilk_db_pool_t* pool, int64_t user_id, int64_t id, csilk_json_t** out_data, ai_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || user_id <= 0 || id <= 0 || !out_data) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Unauthorized");
        return -1;
    }

    csilk_json_t* r = mf_ai_trace_get(pool, user_id, id);
    if (!r || csilk_json_array_size(r) == 0) {
        if (r) {
            csilk_json_free(r);
        }
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "Trace not found");
        return -1;
    }

    csilk_json_t* row = csilk_json_array_get(r, 0);
    csilk_json_t* out = csilk_json_object();
    csilk_json_add_number(out, "id", db_get_num(row, "id"));
    csilk_json_add_number(out, "user_id", db_get_num(row, "user_id"));
    csilk_json_add_number(out, "session_id", db_get_num(row, "session_id"));
    csilk_json_add_string(out, "provider", csilk_json_get_string(row, "provider"));
    csilk_json_add_string(out, "model", csilk_json_get_string(row, "model"));
    csilk_json_add_string(out, "input_messages", csilk_json_get_string(row, "input_messages"));
    csilk_json_add_string(out, "output_content", csilk_json_get_string(row, "output_content"));
    csilk_json_add_string(out, "system_prompt", csilk_json_get_string(row, "system_prompt"));
    csilk_json_add_number(out, "prompt_tokens", db_get_num(row, "prompt_tokens"));
    csilk_json_add_number(out, "completion_tokens", db_get_num(row, "completion_tokens"));
    csilk_json_add_number(out, "total_tokens", db_get_num(row, "total_tokens"));
    csilk_json_add_number(out, "latency_ms", db_get_num(row, "latency_ms"));
    csilk_json_add_number(out, "first_token_ms", db_get_num(row, "first_token_ms"));
    csilk_json_add_number(out, "tokens_per_sec", db_get_num(row, "tokens_per_sec"));
    csilk_json_add_number(out, "cost_usd", db_get_num(row, "cost_usd"));
    csilk_json_add_number(out, "temperature", db_get_num(row, "temperature"));
    csilk_json_add_number(out, "max_tokens", db_get_num(row, "max_tokens"));
    csilk_json_add_number(out, "top_p", db_get_num(row, "top_p"));
    csilk_json_add_string(out, "status", csilk_json_get_string(row, "status"));
    csilk_json_add_string(out, "error_message", csilk_json_get_string(row, "error_message"));
    csilk_json_add_string(out, "metadata", csilk_json_get_string(row, "metadata"));
    csilk_json_add_string(out, "created_at", csilk_json_get_string(row, "created_at"));
    csilk_json_free(r);

    *out_data = out;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}