#include "interfaces/http/controllers/ai_memory_controller_internal.h"
#include "application/ai/memory_usecases.h"
#include <string.h>

static void
api_ai_memories_list_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    const char* q_lid = csilk_ctx_get_query(c, "ledger_id");
    int64_t     ledger_id = 0;
    if (q_lid && q_lid[0]) {
        ledger_id = mf_ai_mem_parse_id_strict(q_lid);
        if (ledger_id < 0) {
            respond_bad_request(c, "无效的 ledger_id");
            return;
        }
    }

    const char* kind = csilk_ctx_get_query(c, "kind");
    const char* status = csilk_ctx_get_query(c, "status");
    const char* source = csilk_ctx_get_query(c, "source");
    const char* inc_dis_str = csilk_ctx_get_query(c, "include_disabled");
    bool        include_disabled = !inc_dis_str || strcmp(inc_dis_str, "0") != 0;
    const char* inc_exp_str = csilk_ctx_get_query(c, "include_expired");
    bool        include_expired = !inc_exp_str || strcmp(inc_exp_str, "0") != 0;

    csilk_json_t* resp = NULL;
    int           code = 0;
    char          msg[256] = {0};
    if (mf_memory_usecase_list(db_get_pool(),
                               user_id,
                               ledger_id,
                               kind,
                               status,
                               source,
                               include_disabled,
                               include_expired,
                               &resp,
                               &code,
                               msg,
                               sizeof(msg)) != 0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, resp);
}

static void
api_ai_memories_create_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "请求体必须为 JSON");
        return;
    }

    mf_memory_save_cmd_t cmd = {0};
    cmd.user_id = user_id;
    cmd.ledger_id = db_get_int(body, "ledger_id");
    cmd.kind = csilk_json_get_string(body, "kind");
    cmd.memory_key = csilk_json_get_string(body, "memory_key");
    cmd.title = csilk_json_get_string(body, "title");
    cmd.content = csilk_json_get_string(body, "content");
    cmd.source = "user";
    cmd.pinned = csilk_json_get(body, "pinned")
                     ? (csilk_json_get_bool(body, "pinned") || db_get_int(body, "pinned") ? 1 : 0)
                     : 0;
    cmd.enabled =
        csilk_json_get(body, "enabled")
            ? (csilk_json_get_bool(body, "enabled") || db_get_int(body, "enabled") ? 1 : 0)
            : 1;
    cmd.locked = csilk_json_get(body, "locked")
                     ? (csilk_json_get_bool(body, "locked") || db_get_int(body, "locked") ? 1 : 0)
                     : 0;
    cmd.expires_at = csilk_json_get_string(body, "expires_at");
    cmd.linked_entity_type = csilk_json_get_string(body, "linked_entity_type");
    cmd.linked_entity_id = db_get_int(body, "linked_entity_id");

    csilk_json_t* resp = NULL;
    int           code = 0;
    char          msg[256] = {0};
    int           rc = mf_memory_usecase_save(db_get_pool(), &cmd, &resp, &code, msg, sizeof(msg));
    csilk_json_free(body);
    if (rc != 0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, resp);
}

static void
api_ai_memories_update_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    int64_t mem_id = mf_ai_mem_parse_id_strict(csilk_ctx_get_param(c, "id"));
    if (mem_id <= 0) {
        respond_bad_request(c, "无效的记忆 ID");
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "请求体必须为 JSON");
        return;
    }

    mf_memory_update_cmd_t cmd = {0};
    cmd.user_id = user_id;
    cmd.id = mem_id;
    cmd.ledger_id = csilk_json_get(body, "ledger_id") ? db_get_int(body, "ledger_id") : -1;
    cmd.kind = csilk_json_get_string(body, "kind");
    cmd.title =
        csilk_json_get(body, "title")
            ? (csilk_json_get_string(body, "title") ? csilk_json_get_string(body, "title") : "")
            : NULL;
    cmd.content =
        csilk_json_get(body, "content")
            ? (csilk_json_get_string(body, "content") ? csilk_json_get_string(body, "content") : "")
            : NULL;
    cmd.pinned = csilk_json_get(body, "pinned")
                     ? (csilk_json_get_bool(body, "pinned") || db_get_int(body, "pinned") ? 1 : 0)
                     : -1;
    cmd.enabled =
        csilk_json_get(body, "enabled")
            ? (csilk_json_get_bool(body, "enabled") || db_get_int(body, "enabled") ? 1 : 0)
            : -1;
    cmd.locked = csilk_json_get(body, "locked")
                     ? (csilk_json_get_bool(body, "locked") || db_get_int(body, "locked") ? 1 : 0)
                     : -1;
    cmd.status = csilk_json_get_string(body, "status");

    const csilk_json_t* exp_node = csilk_json_get(body, "expires_at");
    if (exp_node) {
        if (csilk_json_is_null(exp_node)) {
            cmd.clear_expires_at = true;
        } else {
            const char* es = csilk_json_get_string(body, "expires_at");
            if (!es || !es[0]) {
                cmd.clear_expires_at = true;
            } else {
                cmd.expires_at = es;
            }
        }
    }
    const csilk_json_t* link_type_node = csilk_json_get(body, "linked_entity_type");
    if (link_type_node) {
        const char* lt = csilk_json_is_null(link_type_node)
                             ? NULL
                             : csilk_json_get_string(body, "linked_entity_type");
        int64_t     lid = db_get_int(body, "linked_entity_id");
        if (!lt || !lt[0] || lid <= 0) {
            cmd.clear_link = true;
        } else {
            cmd.linked_entity_type = lt;
            cmd.linked_entity_id = lid;
        }
    }

    csilk_json_t* updated = NULL;
    int           code = 0;
    char          msg[256] = {0};
    int rc = mf_memory_usecase_update(db_get_pool(), &cmd, &updated, &code, msg, sizeof(msg));
    csilk_json_free(body);
    if (rc != 0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, updated);
}

static void
api_ai_memories_delete_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    int64_t mem_id = mf_ai_mem_parse_id_strict(csilk_ctx_get_param(c, "id"));
    if (mem_id <= 0) {
        respond_bad_request(c, "无效的记忆 ID");
        return;
    }
    int  code = 0;
    char msg[256] = {0};
    if (mf_memory_usecase_delete(db_get_pool(), user_id, mem_id, &code, msg, sizeof(msg)) != 0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_number(resp, "deleted", (double)mem_id);
    respond_ok(c, resp);
}

void
register_ai_memory_routes(csilk_app_t* app)
{
    csilk_app_get_ext(app,
                      "/api/ai/memories",
                      api_ai_memories_list_handler,
                      NULL,
                      NULL,
                      "List AI user memories",
                      "Returns persisted user financial memories (global + ledger)");
    csilk_app_post_ext(app,
                       "/api/ai/memories",
                       api_ai_memories_create_handler,
                       NULL,
                       NULL,
                       "Create or upsert AI user memory",
                       "Creates or idempotently updates a long-term financial memory");
    csilk_app_post_ext(app,
                       "/api/ai/memories/batch",
                       api_ai_memories_batch_handler,
                       NULL,
                       NULL,
                       "Batch update AI user memories",
                       "Applies approve/restore/archive/delete/enable/disable/lock/unlock to IDs");
    csilk_app_get_ext(app,
                      "/api/ai/memories/export",
                      api_ai_memories_export_handler,
                      NULL,
                      NULL,
                      "Export AI user memories",
                      "Exports user memories as JSON or Markdown");
    csilk_app_post_ext(app,
                       "/api/ai/memories/import",
                       api_ai_memories_import_handler,
                       NULL,
                       NULL,
                       "Import AI user memories",
                       "Imports user memories with skip/overwrite conflict handling");
    csilk_app_post_ext(app,
                       "/api/ai/memories/distill",
                       api_ai_memories_distill_handler,
                       NULL,
                       NULL,
                       "Distill session candidate memories",
                       "Enqueues background candidate memory distillation for a chat session");
    csilk_app_post_ext(app,
                       "/api/ai/memories/check-stale",
                       api_ai_memories_check_stale_handler,
                       NULL,
                       NULL,
                       "Check stale and cold memories",
                       "Verifies linked entities and identifies unhit old fact memories");
    csilk_app_post_ext(app,
                       "/api/ai/memories/consolidate",
                       api_ai_memories_consolidate_handler,
                       NULL,
                       NULL,
                       "Consolidate AI user memories",
                       "Runs time-decay archival, candidate expiry cleanup, and duplicate merging");
    csilk_app_get_ext(app,
                      "/api/ai/memories/vector/status",
                      api_ai_memories_vector_status_handler,
                      NULL,
                      NULL,
                      "Get AI memory vector sync status",
                      "Returns Qdrant & embedding configuration and indexing progress");
    csilk_app_post_ext(app,
                       "/api/ai/memories/vector/reindex",
                       api_ai_memories_vector_reindex_handler,
                       NULL,
                       NULL,
                       "Reindex AI user memories",
                       "Queues all active memories for vector embedding & Qdrant sync");
    csilk_app_post_ext(app,
                       "/api/ai/memories/vector/test",
                       api_ai_memories_vector_test_handler,
                       NULL,
                       NULL,
                       "Test AI vector & embedding connectivity",
                       "Probes Qdrant health and embedding endpoint");
    csilk_app_post_ext(app,
                       "/api/ai/memories/vector/retry-failed",
                       api_ai_memories_vector_retry_failed_handler,
                       NULL,
                       NULL,
                       "Retry failed vector sync outbox items",
                       "Resets attempts on failed outbox items and kicks sync");
    csilk_app_post_ext(app,
                       "/api/ai/memories/vector/reset-collection",
                       api_ai_memories_vector_reset_collection_handler,
                       NULL,
                       NULL,
                       "Reset Qdrant vector collection",
                       "Admin-only: deletes collection, clears embedded metadata, and reindexes");
    csilk_app_post_ext(app,
                       "/api/ai/memories/:id/approve",
                       api_ai_memories_approve_handler,
                       NULL,
                       NULL,
                       "Approve candidate AI memory",
                       "Promotes a candidate memory to active status");
    csilk_app_post_ext(app,
                       "/api/ai/memories/:id/restore",
                       api_ai_memories_restore_handler,
                       NULL,
                       NULL,
                       "Restore archived AI memory",
                       "Restores an archived memory to active status");
    csilk_app_put_ext(app,
                      "/api/ai/memories/:id",
                      api_ai_memories_update_handler,
                      NULL,
                      NULL,
                      "Update AI user memory",
                      "Updates a saved memory entry");
    csilk_app_delete_ext(app,
                         "/api/ai/memories/:id",
                         api_ai_memories_delete_handler,
                         NULL,
                         NULL,
                         "Delete AI user memory",
                         "Deletes a saved memory entry");

/* pico-agent: 预算相关路由已移除（无金融域耦合） */


}
