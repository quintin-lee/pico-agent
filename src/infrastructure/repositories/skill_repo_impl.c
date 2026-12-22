#include "infrastructure/repositories/skill_repo_impl.h"
#include "common/db.h"
#include "common/sql_builder.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

csilk_json_t*
skill_repo_list_paged(csilk_db_pool_t* pool,
                      int64_t          user_id,
                      const char*      category,
                      int              enabled_only,
                      int64_t          page,
                      int64_t          page_size,
                      int64_t*         out_total)
{
    if (!pool) {
        if (out_total) {
            *out_total = 0;
        }
        return NULL;
    }
    if (page < 1) {
        page = 1;
    }
    if (page_size < 1) {
        page_size = 20;
    }
    if (page_size > 500) {
        page_size = 500;
    }
    int64_t offset = (page - 1) * page_size;

    mf_sql_clause_t where;
    mf_sql_clause_init(&where);
    mf_sql_clause_append(&where, " WHERE user_id = ?");
    mf_sql_clause_bind_i64(&where, user_id);
    if (category && category[0]) {
        mf_sql_clause_append(&where, " AND category = ?");
        mf_sql_clause_bind_str(&where, category);
    }
    if (enabled_only) {
        mf_sql_clause_append(&where, " AND enabled = 1");
    }
    if (!mf_sql_clause_ok(&where)) {
        if (out_total) {
            *out_total = 0;
        }
        return NULL;
    }

    if (out_total) {
        char             cnt_buf[256];
        mf_sql_builder_t cnt_qb;
        mf_sql_init(&cnt_qb, cnt_buf, sizeof(cnt_buf));
        mf_sql_append(&cnt_qb, "SELECT COUNT(*) AS cnt FROM ai_skills");
        mf_sql_append_clause(&cnt_qb, &where);
        if (!mf_sql_ok(&cnt_qb)) {
            *out_total = 0;
            return NULL;
        }
        csilk_json_t* c_rows =
            csilk_db_query_param_json(pool, mf_sql_str(&cnt_qb), mf_sql_params(&cnt_qb));
        *out_total = (c_rows && csilk_json_array_size(c_rows) > 0)
                         ? db_get_int(csilk_json_array_get(c_rows, 0), "cnt")
                         : 0;
        if (c_rows) {
            csilk_json_free(c_rows);
        }
    }

    char             sql[512];
    mf_sql_builder_t qb;
    mf_sql_init(&qb, sql, sizeof(sql));
    mf_sql_append(&qb,
                  "SELECT id, user_id, name, description, license, compatibility, category, tags, "
                  "enabled, instructions_l2, backend, exec_root, exec_path, exec_args, exec_env, "
                  "timeout_ms, max_output_bytes, is_builtin, created_at, updated_at "
                  "FROM ai_skills");
    mf_sql_append_clause(&qb, &where);
    mf_sql_append(&qb, " ORDER BY is_builtin DESC, name ASC LIMIT ? OFFSET ?");
    mf_sql_bind_i64(&qb, page_size);
    mf_sql_bind_i64(&qb, offset);
    if (!mf_sql_ok(&qb)) {
        return NULL;
    }
    return csilk_db_query_param_json(pool, mf_sql_str(&qb), mf_sql_params(&qb));
}

csilk_json_t*
skill_repo_list(csilk_db_pool_t* pool, int64_t user_id, const char* category, int enabled_only)
{
    return skill_repo_list_paged(pool, user_id, category, enabled_only, 1, 500, NULL);
}

csilk_json_t*
skill_repo_get(csilk_db_pool_t* pool, int64_t user_id, int64_t id)
{
    if (!pool) {
        return NULL;
    }
    const char* sql =
        "SELECT id, user_id, name, description, license, compatibility, category, tags, "
        "enabled, instructions_l2, backend, exec_root, exec_path, exec_args, exec_env, "
        "timeout_ms, max_output_bytes, is_builtin, created_at, updated_at "
        "FROM ai_skills WHERE user_id = ? AND id = ?";

    csilk_json_t* arr = csilk_db_query_param_json_typed(
        pool,
        sql,
        (const csilk_db_param_t[]){db_param_i64(user_id), db_param_i64(id), csilk_db_params_end()});
    if (!arr) {
        return NULL;
    }
    if (csilk_json_array_size(arr) == 0) {
        csilk_json_free(arr);
        return NULL;
    }
    csilk_json_t* item = csilk_json_copy(csilk_json_array_get(arr, 0));
    csilk_json_free(arr);
    return item;
}

csilk_json_t*
skill_repo_get_by_name(csilk_db_pool_t* pool, int64_t user_id, const char* name)
{
    if (!pool || !name) {
        return NULL;
    }
    const char* sql =
        "SELECT id, user_id, name, description, license, compatibility, category, tags, "
        "enabled, instructions_l2, backend, exec_root, exec_path, exec_args, exec_env, "
        "timeout_ms, max_output_bytes, is_builtin, created_at, updated_at "
        "FROM ai_skills WHERE user_id = ? AND name = ?";

    csilk_json_t* arr = csilk_db_query_param_json_typed(
        pool,
        sql,
        (const csilk_db_param_t[]){
            db_param_i64(user_id), db_param_text(name), csilk_db_params_end()});
    if (!arr) {
        return NULL;
    }
    if (csilk_json_array_size(arr) == 0) {
        csilk_json_free(arr);
        return NULL;
    }
    csilk_json_t* item = csilk_json_copy(csilk_json_array_get(arr, 0));
    csilk_json_free(arr);
    return item;
}

int64_t
skill_repo_insert(csilk_db_pool_t* pool, int64_t user_id, const mf_skill_t* skill)
{
    if (!pool || !skill) {
        return -1;
    }

    const char* backend_str = (skill->backend == MF_SKILL_BACKEND_REMOTE) ? "remote" : "local";

    const char* sql =
        "INSERT INTO ai_skills (user_id, name, description, license, compatibility, category, "
        "tags, "
        "enabled, instructions_l2, backend, exec_root, exec_path, exec_args, exec_env, "
        "timeout_ms, max_output_bytes, is_builtin, created_at, updated_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, CURRENT_TIMESTAMP, "
        "CURRENT_TIMESTAMP) "
        "RETURNING id";

    const csilk_db_param_t params[] = {
        db_param_i64(user_id),
        db_param_text(skill->name),
        db_param_text(skill->description),
        db_param_text(skill->license[0] ? skill->license : ""),
        db_param_text(skill->compatibility[0] ? skill->compatibility : ""),
        db_param_text(skill->category[0] ? skill->category : "finance"),
        db_param_text(skill->tags[0] ? skill->tags : ""),
        db_param_i64(skill->enabled),
        db_param_text(skill->instructions_l2 ? skill->instructions_l2 : ""),
        db_param_text(backend_str),
        db_param_text(skill->exec_cfg.root[0] ? skill->exec_cfg.root : ""),
        db_param_text(skill->exec_cfg.path[0] ? skill->exec_cfg.path : ""),
        db_param_text(skill->exec_cfg.args[0] ? skill->exec_cfg.args : ""),
        db_param_text(skill->exec_cfg.env[0] ? skill->exec_cfg.env : ""),
        db_param_i64(skill->exec_cfg.timeout_ms > 0 ? skill->exec_cfg.timeout_ms : 30000),
        db_param_i64(skill->exec_cfg.max_output_bytes > 0 ? skill->exec_cfg.max_output_bytes
                                                          : 65536),
        db_param_i64(skill->is_builtin ? 1 : 0),
        csilk_db_params_end()};

    csilk_json_t* res = csilk_db_query_param_json_typed(pool, sql, params);
    if (!res) {
        return -1;
    }

    int64_t new_id = -1;
    if (csilk_json_array_size(res) > 0) {
        csilk_json_t* row = csilk_json_array_get(res, 0);
        new_id = (int64_t)db_get_num(row, "id");
    }
    csilk_json_free(res);
    return new_id;
}

int
skill_repo_update(csilk_db_pool_t* pool, int64_t user_id, int64_t id, const mf_skill_t* skill)
{
    if (!pool || !skill) {
        return -1;
    }

    const char* backend_str = (skill->backend == MF_SKILL_BACKEND_REMOTE) ? "remote" : "local";

    const char* sql =
        "UPDATE ai_skills SET "
        "description = ?, license = ?, compatibility = ?, category = ?, tags = ?, "
        "enabled = ?, instructions_l2 = ?, backend = ?, exec_root = ?, exec_path = ?, exec_args = "
        "?, exec_env = ?, "
        "timeout_ms = ?, max_output_bytes = ?, updated_at = CURRENT_TIMESTAMP "
        "WHERE user_id = ? AND id = ? RETURNING id";

    const csilk_db_param_t params[] = {
        db_param_text(skill->description),
        db_param_text(skill->license[0] ? skill->license : ""),
        db_param_text(skill->compatibility[0] ? skill->compatibility : ""),
        db_param_text(skill->category[0] ? skill->category : "finance"),
        db_param_text(skill->tags[0] ? skill->tags : ""),
        db_param_i64(skill->enabled ? 1 : 0),
        db_param_text(skill->instructions_l2 ? skill->instructions_l2 : ""),
        db_param_text(backend_str),
        db_param_text(skill->exec_cfg.root[0] ? skill->exec_cfg.root : ""),
        db_param_text(skill->exec_cfg.path[0] ? skill->exec_cfg.path : ""),
        db_param_text(skill->exec_cfg.args[0] ? skill->exec_cfg.args : ""),
        db_param_text(skill->exec_cfg.env[0] ? skill->exec_cfg.env : ""),
        db_param_i64(skill->exec_cfg.timeout_ms > 0 ? skill->exec_cfg.timeout_ms : 30000),
        db_param_i64(skill->exec_cfg.max_output_bytes > 0 ? skill->exec_cfg.max_output_bytes
                                                          : 65536),
        db_param_i64(user_id),
        db_param_i64(id),
        csilk_db_params_end()};

    csilk_json_t* res = csilk_db_query_param_json_typed(pool, sql, params);
    if (!res) {
        return -1;
    }
    int success = (csilk_json_array_size(res) > 0) ? 0 : -1;
    csilk_json_free(res);
    return success;
}

int
skill_repo_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id)
{
    if (!pool) {
        return -1;
    }
    const char*   sql = "DELETE FROM ai_skills WHERE user_id = ? AND id = ? RETURNING id";
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        sql,
        (const csilk_db_param_t[]){db_param_i64(user_id), db_param_i64(id), csilk_db_params_end()});
    if (!res) {
        return -1;
    }
    int success = (csilk_json_array_size(res) > 0) ? 0 : -1;
    csilk_json_free(res);
    return success;
}

int
skill_repo_toggle(csilk_db_pool_t* pool, int64_t user_id, int64_t id, int enabled)
{
    if (!pool) {
        return -1;
    }
    const char*   sql = "UPDATE ai_skills SET enabled = ?, updated_at = CURRENT_TIMESTAMP WHERE "
                        "user_id = ? AND id = ? RETURNING id";
    csilk_json_t* res =
        csilk_db_query_param_json_typed(pool,
                                        sql,
                                        (const csilk_db_param_t[]){db_param_i64(enabled ? 1 : 0),
                                                                   db_param_i64(user_id),
                                                                   db_param_i64(id),
                                                                   csilk_db_params_end()});
    if (!res) {
        return -1;
    }
    int success = (csilk_json_array_size(res) > 0) ? 0 : -1;
    csilk_json_free(res);
    return success;
}
