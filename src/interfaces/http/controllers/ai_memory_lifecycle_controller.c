#include "interfaces/http/controllers/ai_memory_controller_internal.h"
#include "application/ai/memory_usecases.h"
#include "application/auth/usecases.h"
#include <stdlib.h>
#include <string.h>

void
api_ai_memories_vector_status_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    csilk_json_t* resp = NULL;
    int           code = 0;
    char          msg[256] = {0};
    if (mf_memory_usecase_vector_status(db_get_pool(), user_id, &resp, &code, msg, sizeof(msg)) !=
        0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, resp);
}

void
api_ai_memories_vector_reindex_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    csilk_json_t* resp = NULL;
    int           code = 0;
    char          msg[256] = {0};
    if (mf_memory_usecase_vector_reindex(db_get_pool(), user_id, &resp, &code, msg, sizeof(msg)) !=
        0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, resp);
}

void
api_ai_memories_vector_test_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    if (!auth_usecase_is_instance_admin(db_get_pool(), user_id)) {
        respond_error(c, 1004, "Only the instance administrator may test vector service config");
        return;
    }
    csilk_json_t* body = mf_bind_json(c);
    csilk_json_t* resp = NULL;
    int           code = 0;
    char          msg[256] = {0};
    int           rc = mf_memory_usecase_vector_test(body, &resp, &code, msg, sizeof(msg));
    if (body) {
        csilk_json_free(body);
    }
    if (rc != 0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, resp);
}

void
api_ai_memories_vector_retry_failed_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    csilk_json_t* resp = NULL;
    int           code = 0;
    char          msg[256] = {0};
    if (mf_memory_usecase_vector_retry_failed(
            db_get_pool(), user_id, &resp, &code, msg, sizeof(msg)) != 0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, resp);
}

void
api_ai_memories_vector_reset_collection_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    if (!auth_usecase_is_instance_admin(db_get_pool(), user_id)) {
        respond_error(c, 1004, "Only the instance administrator may rebuild the vector collection");
        return;
    }
    csilk_json_t* resp = NULL;
    int           code = 0;
    char          msg[256] = {0};
    if (mf_memory_usecase_vector_reset_collection(db_get_pool(), &resp, &code, msg, sizeof(msg)) !=
        0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, resp);
}

static void
handle_memory_id_transition(csilk_ctx_t* c, bool is_approve)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    int64_t mem_id = mf_ai_mem_parse_id_strict(csilk_ctx_get_param(c, "id"));
    if (mem_id <= 0) {
        respond_bad_request(c, "Invalid memory ID");
        return;
    }
    csilk_json_t* resp = NULL;
    int           code = 0;
    char          msg[256] = {0};
    int           rc = is_approve ? mf_memory_usecase_approve(
                                        db_get_pool(), user_id, mem_id, &resp, &code, msg, sizeof(msg))
                                  : mf_memory_usecase_restore(
                                        db_get_pool(), user_id, mem_id, &resp, &code, msg, sizeof(msg));
    if (rc != 0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, resp);
}

void
api_ai_memories_approve_handler(csilk_ctx_t* c)
{
    handle_memory_id_transition(c, true);
}

void
api_ai_memories_restore_handler(csilk_ctx_t* c)
{
    handle_memory_id_transition(c, false);
}

void
api_ai_memories_batch_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }
    const csilk_json_t* ids = csilk_json_get(body, "ids");
    const char*         action = csilk_json_get_string(body, "action");
    csilk_json_t*       resp = NULL;
    int                 code = 0;
    char                msg[256] = {0};
    int                 rc = mf_memory_usecase_batch(
        db_get_pool(), user_id, ids, action, &resp, &code, msg, sizeof(msg));
    csilk_json_free(body);
    if (rc != 0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, resp);
}

void
api_ai_memories_export_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    const char*   fmt = csilk_ctx_get_query(c, "format");
    csilk_json_t* json_doc = NULL;
    char*         md_str = NULL;
    int           code = 0;
    char          msg[256] = {0};
    if (mf_memory_usecase_export(
            db_get_pool(), user_id, fmt, &json_doc, &md_str, &code, msg, sizeof(msg)) != 0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    if (md_str) {
        csilk_status(c, CSILK_STATUS_OK);
        csilk_ctx_set_header(c, "Content-Type", "text/markdown; charset=utf-8");
        csilk_ctx_set_header(
            c, "Content-Disposition", "attachment; filename=\"pico-agent-memories.md\"");
        (void)csilk_response_write(c, (const uint8_t*)md_str, strlen(md_str));
        csilk_response_end(c);
        free(md_str);
        return;
    }
    respond_ok(c, json_doc);
}

void
api_ai_memories_import_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }
    const csilk_json_t* arr = csilk_json_is_array(body) ? body : csilk_json_get(body, "memories");
    const char*         mode =
        csilk_json_is_object(body) ? csilk_json_get_string(body, "conflict_mode") : NULL;
    csilk_json_t* resp = NULL;
    int           code = 0;
    char          msg[256] = {0};
    int           rc =
        mf_memory_usecase_import(db_get_pool(), user_id, arr, mode, &resp, &code, msg, sizeof(msg));
    csilk_json_free(body);
    if (rc != 0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, resp);
}

void
api_ai_memories_distill_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }
    int64_t       sid = db_get_int(body, "session_id");
    csilk_json_t* resp = NULL;
    int           code = 0;
    char          msg[256] = {0};
    int           rc = mf_memory_usecase_distill_session(
        db_get_pool(), user_id, sid, &resp, &code, msg, sizeof(msg));
    csilk_json_free(body);
    if (rc != 0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, resp);
}

void
api_ai_memories_check_stale_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    csilk_json_t* resp = NULL;
    int           code = 0;
    char          msg[256] = {0};
    if (mf_memory_usecase_check_stale(db_get_pool(), user_id, &resp, &code, msg, sizeof(msg)) !=
        0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, resp);
}

void
api_ai_memories_consolidate_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    csilk_json_t* body = mf_bind_json(c);
    bool          dry_run = false;
    if (body) {
        if (csilk_json_get(body, "dry_run")) {
            dry_run = csilk_json_get_bool(body, "dry_run") || db_get_int(body, "dry_run") != 0;
        }
        csilk_json_free(body);
    }
    csilk_json_t* resp = NULL;
    int           code = 0;
    char          msg[256] = {0};
    if (mf_memory_usecase_consolidate(
            db_get_pool(), user_id, dry_run, &resp, &code, msg, sizeof(msg)) != 0) {
        mf_ai_mem_respond_usecase_err(c, code, msg);
        return;
    }
    respond_ok(c, resp);
}
