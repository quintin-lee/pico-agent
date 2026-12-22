#include "application/ai/memory_usecases_internal.h"
#include "common/db.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "services/ai/memory/memory_sync.h"
#include "services/ai/memory/user_memory.h"
#include <stdio.h>
#include <string.h>

int
mf_memory_usecase_update(csilk_db_pool_t*                         pool,
                         const mf_memory_update_cmd_t* cmd,
                         csilk_json_t**                out_data,
                         int*                          out_code,
                         char*                         out_msg,
                         size_t                        msg_sz)
{
    if (!pool || !cmd || cmd->user_id <= 0 || cmd->id <= 0 || !out_data) {
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1002, "参数错误");
        return -1;
    }
    ai_memory_sync_flush_completions(pool);

    if (cmd->kind && cmd->kind[0] && !ai_user_memory_validate_kind(cmd->kind)) {
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1002, "invalid kind");
        return -1;
    }
    if (cmd->status && cmd->status[0] && !mf_mem_is_valid_status_val(cmd->status)) {
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1002, "invalid status");
        return -1;
    }
    if (!cmd->clear_expires_at && cmd->expires_at && !mf_mem_is_valid_date_prefix(cmd->expires_at)) {
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1002, "expires_at 日期格式必须为 YYYY-MM-DD");
        return -1;
    }
    if (!cmd->clear_link && cmd->linked_entity_type &&
        !mf_mem_is_valid_entity_type(cmd->linked_entity_type)) {
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1002, "invalid linked_entity_type");
        return -1;
    }
    if (cmd->ledger_id > 0 && mf_mem_check_ledger_perm(pool, cmd->user_id, cmd->ledger_id, true) != 0) {
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1004, "Forbidden: editor permission required");
        return -1;
    }

    char        clean_title[200];
    const char* title_arg = NULL;
    if (cmd->title) {
        ai_user_memory_sanitize_text(cmd->title, clean_title, sizeof(clean_title));
        title_arg = clean_title;
    }
    char        clean_content[960];
    const char* content_arg = NULL;
    if (cmd->content) {
        ai_user_memory_sanitize_text(cmd->content, clean_content, sizeof(clean_content));
        if (!clean_content[0]) {
            mf_mem_set_err_out(out_code, out_msg, msg_sz, 1002, "content 不能为空");
            return -1;
        }
        content_arg = clean_content;
    }

    csilk_json_t* cur = mf_ai_memory_repo_get(pool, cmd->user_id, cmd->id);
    if (!cur) {
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1003, "记忆条目不存在或无权限");
        return -1;
    }
    if (cmd->ledger_id >= 0 && cmd->ledger_id != db_get_int(cur, "ledger_id")) {
        const char*   mk = csilk_json_get_string(cur, "memory_key");
        csilk_json_t* dup = mf_ai_memory_repo_find_by_key(pool, cmd->user_id, cmd->ledger_id, mk);
        if (dup) {
            csilk_json_free(dup);
            csilk_json_free(cur);
            mf_mem_set_err_out(
                out_code, out_msg, msg_sz, 1004, "目标作用域已存在相同 memory_key 的记忆");
            return -1;
        }
    }
    csilk_json_free(cur);

    csilk_db_pool_t* db = pool;
    db_tx_scope_t    scope;
    if (db_tx_scope_begin(db, "memory_usecase_update", &scope) != 0) {
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 500, "开启事务失败");
        return -1;
    }

    if (mf_ai_memory_repo_update_ex(pool,
                                    cmd->user_id,
                                    cmd->id,
                                    cmd->ledger_id,
                                    cmd->kind,
                                    title_arg,
                                    content_arg,
                                    cmd->pinned,
                                    cmd->enabled,
                                    cmd->locked,
                                    cmd->status,
                                    cmd->expires_at,
                                    cmd->clear_expires_at) != 0) {
        db_tx_scope_rollback(db, &scope);
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1003, "更新记忆失败");
        return -1;
    }

    if (cmd->status && strcmp(cmd->status, "active") == 0 &&
        mf_ai_memory_repo_clear_archive_meta(pool, cmd->user_id, cmd->id) != 0) {
        db_tx_scope_rollback(db, &scope);
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 500, "清理归档标记失败");
        return -1;
    }

    bool update_link = cmd->clear_link || (cmd->linked_entity_type != NULL);
    bool clear_stale = (content_arg != NULL) || update_link;
    if (update_link || clear_stale) {
        const char* lt = cmd->clear_link ? "" : cmd->linked_entity_type;
        int64_t     lid = cmd->clear_link ? 0 : cmd->linked_entity_id;
        (void)mf_ai_memory_repo_update_link_stale(
            pool, cmd->user_id, cmd->id, update_link, lt, lid, clear_stale, "");
    }

    csilk_json_t* updated = mf_ai_memory_repo_get(pool, cmd->user_id, cmd->id);
    if (updated) {
        mf_memory_usecase_enqueue_sync_in_tx(pool, cmd->user_id, updated);
    }

    if (db_tx_scope_commit(db, &scope) != 0) {
        db_tx_scope_rollback(db, &scope);
        if (updated) {
            csilk_json_free(updated);
        }
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 500, "提交更新事务失败");
        return -1;
    }

    ai_memory_sync_kick(pool);
    *out_data = updated ? updated : csilk_json_object();
    mf_mem_set_err_out(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

int
mf_memory_usecase_delete_ex(csilk_db_pool_t*          pool,
                            int64_t        user_id,
                            int64_t        id,
                            bool           from_ai,
                            csilk_json_t** out_previous,
                            int*           out_code,
                            char*          out_msg,
                            size_t         msg_sz)
{
    if (out_previous) {
        *out_previous = NULL;
    }
    if (!pool || user_id <= 0 || id <= 0) {
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1002, "无效的记忆 ID");
        return -1;
    }
    ai_memory_sync_flush_completions(pool);

    csilk_json_t* existing = mf_ai_memory_repo_get(pool, user_id, id);
    if (!existing) {
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1003, "记忆条目不存在或无权限");
        return -1;
    }
    if (from_ai && db_get_int(existing, "locked") == 1) {
        csilk_json_free(existing);
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1004, "该记忆已被用户锁定，AI 无法删除");
        return -1;
    }
    csilk_json_t* prev_snap = out_previous ? mf_mem_build_snapshot(existing) : NULL;
    csilk_json_free(existing);

    csilk_db_pool_t* db = pool;
    db_tx_scope_t    scope;
    if (db_tx_scope_begin(db, "memory_usecase_delete", &scope) != 0) {
        if (prev_snap) {
            csilk_json_free(prev_snap);
        }
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 500, "开启事务失败");
        return -1;
    }
    if (mf_ai_memory_repo_delete(pool, user_id, id) != 0) {
        db_tx_scope_rollback(db, &scope);
        if (prev_snap) {
            csilk_json_free(prev_snap);
        }
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1003, "记忆条目不存在或无权限");
        return -1;
    }
    (void)mf_ai_memory_outbox_enqueue(pool, user_id, id, "delete", "{}");
    if (db_tx_scope_commit(db, &scope) != 0) {
        db_tx_scope_rollback(db, &scope);
        if (prev_snap) {
            csilk_json_free(prev_snap);
        }
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 500, "提交删除事务失败");
        return -1;
    }
    ai_memory_sync_kick(pool);
    if (out_previous) {
        *out_previous = prev_snap;
    }
    mf_mem_set_err_out(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

int
mf_memory_usecase_delete(
    csilk_db_pool_t* pool, int64_t user_id, int64_t id, int* out_code, char* out_msg, size_t msg_sz)
{
    return mf_memory_usecase_delete_ex(
        pool, user_id, id, false, NULL, out_code, out_msg, msg_sz);
}

int
mf_memory_usecase_delete_by_key_ex(csilk_db_pool_t*          pool,
                                   int64_t        user_id,
                                   int64_t        ledger_id,
                                   const char*    memory_key,
                                   bool           from_ai,
                                   int64_t*       out_deleted_id,
                                   csilk_json_t** out_previous,
                                   int*           out_code,
                                   char*          out_msg,
                                   size_t         msg_sz)
{
    if (out_previous) {
        *out_previous = NULL;
    }
    if (!pool || user_id <= 0 || !memory_key || !memory_key[0]) {
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1002, "请提供有效的 memory_key");
        return -1;
    }
    if (ledger_id > 0 && mf_mem_check_ledger_perm(pool, user_id, ledger_id, true) != 0) {
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1004, "Forbidden: editor permission required");
        return -1;
    }
    ai_memory_sync_flush_completions(pool);

    char norm_key[72];
    ai_user_memory_normalize_key(memory_key, NULL, norm_key, sizeof(norm_key));

    int64_t       target_lid = (ledger_id > 0) ? ledger_id : 0;
    csilk_json_t* existing =
        mf_ai_memory_repo_find_by_key(pool, user_id, target_lid, norm_key);
    if (!existing && target_lid > 0) {
        target_lid = 0;
        existing = mf_ai_memory_repo_find_by_key(pool, user_id, 0, norm_key);
    }
    if (!existing) {
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1003, "未找到对应的 memory_key");
        return -1;
    }
    if (from_ai && db_get_int(existing, "locked") == 1) {
        csilk_json_free(existing);
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1004, "该记忆已被用户锁定，AI 无法删除");
        return -1;
    }
    int64_t       did = db_get_int(existing, "id");
    csilk_json_t* prev_snap = out_previous ? mf_mem_build_snapshot(existing) : NULL;
    csilk_json_free(existing);

    csilk_db_pool_t* db = pool;
    db_tx_scope_t    scope;
    if (db_tx_scope_begin(db, "memory_usecase_del_key", &scope) != 0) {
        if (prev_snap) {
            csilk_json_free(prev_snap);
        }
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 500, "开启事务失败");
        return -1;
    }
    if (mf_ai_memory_repo_delete(pool, user_id, did) != 0) {
        db_tx_scope_rollback(db, &scope);
        if (prev_snap) {
            csilk_json_free(prev_snap);
        }
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 1003, "未找到对应的 memory_key");
        return -1;
    }
    (void)mf_ai_memory_outbox_enqueue(pool, user_id, did, "delete", "{}");
    if (db_tx_scope_commit(db, &scope) != 0) {
        db_tx_scope_rollback(db, &scope);
        if (prev_snap) {
            csilk_json_free(prev_snap);
        }
        mf_mem_set_err_out(out_code, out_msg, msg_sz, 500, "提交删除事务失败");
        return -1;
    }
    if (out_deleted_id) {
        *out_deleted_id = did;
    }
    if (out_previous) {
        *out_previous = prev_snap;
    }
    ai_memory_sync_kick(pool);
    mf_mem_set_err_out(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

int
mf_memory_usecase_delete_by_key(csilk_db_pool_t*       pool,
                                int64_t     user_id,
                                int64_t     ledger_id,
                                const char* memory_key,
                                int64_t*    out_deleted_id,
                                int*        out_code,
                                char*       out_msg,
                                size_t      msg_sz)
{
    return mf_memory_usecase_delete_by_key_ex(pool,
                                              user_id,
                                              ledger_id,
                                              memory_key,
                                              false,
                                              out_deleted_id,
                                              NULL,
                                              out_code,
                                              out_msg,
                                              msg_sz);
}
