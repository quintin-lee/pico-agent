#include "application/ai/usecases.h"
#include "domain/ai/entity.h"
#include "domain/ai/rules.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "infrastructure/repositories/ai_trace_repo_impl.h"
#include "infrastructure/repositories/ai_repo_impl.h"
#include "services/ai_workflow_service.h"
#include "common/db.h"
#include "csilk/csilk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int
ai_usecase_sessions_list(csilk_db_pool_t*                pool,
                         int64_t              user_id,
                         int64_t              page,
                         int64_t              page_size,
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
        snprintf(out_res->message, sizeof(out_res->message), "未授权");
        return -1;
    }

    int64_t       total = 0;
    csilk_json_t* list =
        mf_ai_session_list(pool, user_id, page, page_size, &total);
    if (!list) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "查询失败");
        return -1;
    }

    *out_data = list;
    *out_total = total;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_sessions_sync(csilk_db_pool_t*       pool,
                         int64_t                user_id,
                         int64_t                since_ts,
                         csilk_json_t**         out_data,
                         ai_usecase_result_t*   out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || user_id <= 0 || !out_data) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "未授权");
        return -1;
    }
    if (since_ts < 0) {
        since_ts = 0;
    }

    csilk_json_t* list = mf_ai_session_list_since(pool, user_id, since_ts, 100);
    if (!list) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "查询失败");
        return -1;
    }
    *out_data = list;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_messages_sync(csilk_db_pool_t*       pool,
                         int64_t                user_id,
                         int64_t                session_id,
                         int64_t                after_id,
                         csilk_json_t**         out_data,
                         ai_usecase_result_t*   out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || user_id <= 0 || session_id <= 0 || !out_data) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "未授权");
        return -1;
    }
    if (after_id < 0) {
        after_id = 0;
    }

    csilk_json_t* sess = mf_ai_session_get(pool, user_id, session_id);
    if (!sess) {
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "会话不存在");
        return -1;
    }
    csilk_json_free(sess);

    csilk_json_t* list = mf_ai_message_list_after(pool, session_id, after_id, 200);
    if (!list) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "查询会话消息失败");
        return -1;
    }
    *out_data = list;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_sessions_create(csilk_db_pool_t*                          pool,
                           const ai_create_session_cmd_t* cmd,
                           int64_t*                       out_id,
                           ai_usecase_result_t*           out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !cmd || cmd->user_id <= 0 || !out_id) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "未授权");
        return -1;
    }

    char title_buf[128];
    char err[256];
    if (mf_ai_rule_validate_session_title(
            cmd->title, title_buf, sizeof(title_buf), err, sizeof(err)) != 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "%s", err);
        return -1;
    }

    int64_t id = mf_ai_session_insert(
        pool, cmd->user_id, title_buf, cmd->model, cmd->provider);
    if (id <= 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "创建失败");
        return -1;
    }

    *out_id = id;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_sessions_get(
    csilk_db_pool_t* pool, int64_t user_id, int64_t id, csilk_json_t** out_data, ai_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || user_id <= 0 || id <= 0 || !out_data) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "未授权");
        return -1;
    }

    csilk_json_t* r = mf_ai_session_get(pool, user_id, id);
    if (!r || !csilk_json_is_array(r) || csilk_json_array_size(r) == 0) {
        if (r) {
            csilk_json_free(r);
        }
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "会话不存在");
        return -1;
    }

    const csilk_json_t* first = csilk_json_array_get(r, 0);
    size_t              slen = 0;
    char*               s = first ? csilk_json_serialize(first, &slen) : NULL;
    csilk_json_t*       obj = s ? csilk_json_parse(s) : NULL;
    free(s);
    csilk_json_free(r);
    if (!obj) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "会话解析失败");
        return -1;
    }

    *out_data = obj;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_sessions_update(csilk_db_pool_t*                          pool,
                           const ai_update_session_cmd_t* cmd,
                           ai_usecase_result_t*           out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !cmd || cmd->user_id <= 0 || cmd->id <= 0) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "未授权");
        return -1;
    }

    int ok =
        mf_ai_session_update(pool, cmd->user_id, cmd->id, cmd->title, cmd->model);
    if (!ok) {
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "会话不存在");
        return -1;
    }

    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_sessions_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id, ai_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || user_id <= 0 || id <= 0) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "未授权");
        return -1;
    }

    csilk_db_pool_t* p = pool;

    /* 先校验归属：FK 依赖要求子表(ai_traces)先删，而按 session_id 清 trace 必须在
     * 确认会话属于该用户之后执行，避免用他人会话 id 删掉其 trace */
    csilk_json_t* exist = mf_ai_session_get(p, user_id, id);
    if (!exist) {
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "会话不存在");
        return -1;
    }
    csilk_json_free(exist);

    /* 应用层级联清理附属 trace：旧库 ai_traces.session_id FK 无 ON DELETE 行为
     * （SQLite 无法 ALTER 约束；PRAGMA foreign_keys=ON 时直接删会话会 FK 失败）；
     * PG 新库/重放 V018 后已有 ON DELETE CASCADE，此 DELETE 幂等无害。
     * 必须先删子表再删会话，两步同事务保证不留半清理状态。 */
    db_tx_scope_t scope = {0};
    if (db_tx_scope_begin(p, "ai_session_delete", &scope) != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "开启数据库事务失败");
        return -1;
    }
    if (mf_ai_trace_repo_delete_by_session(p, user_id, id) != 0) {
        db_tx_scope_rollback(p, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "删除会话追踪失败");
        return -1;
    }
    int ok = mf_ai_session_delete(p, user_id, id);
    if (!ok) {
        db_tx_scope_rollback(p, &scope);
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "会话不存在");
        return -1;
    }
    if (db_tx_scope_commit(p, &scope) != 0) {
        db_tx_scope_rollback(p, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "提交事务失败");
        return -1;
    }

    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_messages_list(csilk_db_pool_t*                pool,
                         int64_t              user_id,
                         int64_t              session_id,
                         int64_t              page,
                         int64_t              page_size,
                         csilk_json_t**       out_data,
                         int64_t*             out_total,
                         ai_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || user_id <= 0 || session_id <= 0 || !out_data || !out_total) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "未授权");
        return -1;
    }

    csilk_json_t* sess = mf_ai_session_get(pool, user_id, session_id);
    if (!sess) {
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "会话不存在");
        return -1;
    }
    csilk_json_free(sess);

    int64_t       total = 0;
    csilk_json_t* list =
        mf_ai_message_list(pool, session_id, page, page_size, &total);
    if (!list) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "查询会话消息失败");
        return -1;
    }

    *out_data = list;
    *out_total = total;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_workflows_list(csilk_json_t** out_data, ai_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!out_data) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "参数错误");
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
        snprintf(out_res->message, sizeof(out_res->message), "未授权");
        return -1;
    }

    int64_t       total = 0;
    csilk_json_t* list =
        mf_ai_trace_list(pool, user_id, page, page_size, provider, model, &total);
    if (!list) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "查询 Trace 失败");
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
        snprintf(out_res->message, sizeof(out_res->message), "未授权");
        return -1;
    }

    csilk_json_t* r = mf_ai_trace_stats(pool, user_id);
    if (!r) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "查询统计失败");
        return -1;
    }

    csilk_json_t* stats = csilk_json_array_get(r, 0);
    csilk_json_t* out = csilk_json_object();
    csilk_json_add_number(out, "total_traces", db_get_int(stats, "total_traces"));
    csilk_json_add_number(out, "total_tokens", db_get_int(stats, "total_tokens"));
    csilk_json_add_number(out, "avg_latency_ms", db_get_num(stats, "avg_latency_ms"));
    csilk_json_add_number(out, "avg_first_token_ms", db_get_num(stats, "avg_first_token_ms"));
    /* repo 已聚合但此前被丢弃的字段：前端统计卡与类型定义均期待它们 */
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
        snprintf(out_res->message, sizeof(out_res->message), "未授权");
        return -1;
    }

    csilk_json_t* r = mf_ai_trace_get(pool, user_id, id);
    if (!r || csilk_json_array_size(r) == 0) {
        if (r) {
            csilk_json_free(r);
        }
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "Trace 不存在");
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

void
ai_usecase_mark_action_executed(csilk_db_pool_t* pool, int64_t user_id, const char* draft_token)
{
    if (!pool || user_id <= 0 || !draft_token || !draft_token[0]) {
        return;
    }
    mf_ai_repo_mark_draft_executed(pool, user_id, draft_token);
}
