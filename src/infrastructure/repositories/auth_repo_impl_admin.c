#include "infrastructure/repositories/auth_repo_impl_priv.h"
#include "common/db.h"
#include "common/sql_builder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int
mf_auth_repo_find_by_oauth(csilk_db_pool_t* pool,
                           const char*      provider,
                           const char*      oauth_id,
                           mf_user_t*       out_user)
{
    if (!pool || !provider || !provider[0] || !oauth_id || !oauth_id[0] || !out_user) {
        return -1;
    }
    memset(out_user, 0, sizeof(*out_user));
    csilk_json_t* res = csilk_db_query_param_json(
        pool,
        "SELECT id, username, token_version, totp_secret, totp_enabled, "
        "totp_backup_codes, COALESCE(oauth_provider, '') AS oauth_provider, "
        "COALESCE(role, 'user') AS role, COALESCE(disabled, 0) AS disabled, "
        "COALESCE(CAST(created_at AS TEXT), '') AS created_at "
        "FROM users WHERE oauth_provider = ? AND oauth_id = ?",
        (const char*[]){provider, oauth_id, NULL});
    if (!res || csilk_json_array_size(res) == 0) {
        if (res) {
            csilk_json_free(res);
        }
        return 1;
    }
    auth_repo_impl_priv_populate_user_from_row(csilk_json_array_get(res, 0), out_user);
    csilk_json_free(res);
    return 0;
}

int
mf_auth_repo_create_oauth(csilk_db_pool_t* pool,
                          const char*      username,
                          const char*      provider,
                          const char*      oauth_id,
                          int64_t*         out_id)
{
    if (!pool || !username || !username[0] || !provider || !provider[0] || !oauth_id ||
        !oauth_id[0] || !out_id) {
        return -1;
    }
    csilk_json_t* res = csilk_db_query_param_json(
        pool,
        "INSERT INTO users (username, password, token_version, oauth_provider, oauth_id, role) "
        "VALUES (?, '', 0, ?, ?, 'user') RETURNING id",
        (const char*[]){username, provider, oauth_id, NULL});
    int64_t id = 0;
    if (res && csilk_json_array_size(res) > 0) {
        id = db_get_int(csilk_json_array_get(res, 0), "id");
    }
    if (res) {
        csilk_json_free(res);
    }
    if (id <= 0) {
        *out_id = -1;
        return -1;
    }
    *out_id = id;
    return 0;
}

static void
escape_like_pattern(const char* src, char* dst, size_t dst_cap)
{
    if (!dst || dst_cap == 0) {
        return;
    }
    size_t j = 0;
    if (j + 1 < dst_cap) {
        dst[j++] = '%';
    }
    if (src) {
        for (size_t i = 0; src[i] && j + 3 < dst_cap; i++) {
            char ch = src[i];
            if (ch == '!' || ch == '%' || ch == '_') {
                dst[j++] = '!';
            }
            dst[j++] = ch;
        }
    }
    if (j + 1 < dst_cap) {
        dst[j++] = '%';
    }
    dst[j] = '\0';
}

int
mf_auth_repo_list_users(csilk_db_pool_t*    pool,
                        int64_t             page,
                        int64_t             page_size,
                        const char*         keyword,
                        const char*         role_filter,
                        int                 disabled_filter,
                        mf_user_summary_t** out_items,
                        int*                out_count,
                        int64_t*            out_total)
{
    if (!pool || !out_items || !out_count) {
        return -1;
    }
    *out_items = NULL;
    *out_count = 0;
    if (out_total) {
        *out_total = 0;
    }

    if (page < 1) {
        page = 1;
    }
    if (page_size < 1) {
        page_size = 20;
    }
    if (page_size > 200) {
        page_size = 200;
    }
    int64_t offset = (page - 1) * page_size;

    mf_sql_clause_t where;
    mf_sql_clause_init(&where);
    mf_sql_clause_append(&where, "WHERE 1=1");

    char kw_buf[256] = {0};
    if (keyword && keyword[0]) {
        escape_like_pattern(keyword, kw_buf, sizeof(kw_buf));
        mf_sql_clause_append(&where, " AND LOWER(username) LIKE LOWER(?) ESCAPE '!'");
        mf_sql_clause_bind_str(&where, kw_buf);
    }
    if (role_filter && (strcmp(role_filter, "admin") == 0 || strcmp(role_filter, "user") == 0)) {
        mf_sql_clause_append(&where, " AND COALESCE(role, 'user') = ?");
        mf_sql_clause_bind_str(&where, role_filter);
    }
    if (disabled_filter == 0) {
        mf_sql_clause_append(&where, " AND COALESCE(disabled, 0) = 0");
    } else if (disabled_filter == 1) {
        mf_sql_clause_append(&where, " AND COALESCE(disabled, 0) != 0");
    }
    if (!mf_sql_clause_ok(&where)) {
        return -1;
    }

    csilk_db_pool_t* db_pool = pool;

    if (out_total) {
        char             cnt_buf[768];
        mf_sql_builder_t cnt_qb;
        mf_sql_init(&cnt_qb, cnt_buf, sizeof(cnt_buf));
        mf_sql_append(&cnt_qb, "SELECT COUNT(*) AS total FROM users ");
        mf_sql_append_clause(&cnt_qb, &where);
        if (!mf_sql_ok(&cnt_qb)) {
            return -1;
        }
        csilk_json_t* cres =
            csilk_db_query_param_json(db_pool, mf_sql_str(&cnt_qb), mf_sql_params(&cnt_qb));
        if (cres) {
            if (csilk_json_array_size(cres) > 0) {
                *out_total = db_get_int(csilk_json_array_get(cres, 0), "total");
            }
            csilk_json_free(cres);
        }
    }

    char             list_buf[1024];
    mf_sql_builder_t list_qb;
    mf_sql_init(&list_qb, list_buf, sizeof(list_buf));
    mf_sql_append(&list_qb,
                  "SELECT id, username, COALESCE(role, 'user') AS role, "
                  "COALESCE(disabled, 0) AS disabled, totp_enabled, "
                  "COALESCE(oauth_provider, '') AS oauth_provider, "
                  "COALESCE(CAST(created_at AS TEXT), '') AS created_at "
                  "FROM users ");
    mf_sql_append_clause(&list_qb, &where);
    mf_sql_append(&list_qb, " ORDER BY id ASC LIMIT ? OFFSET ?");
    mf_sql_bind_i64(&list_qb, page_size);
    mf_sql_bind_i64(&list_qb, offset);
    if (!mf_sql_ok(&list_qb)) {
        return -1;
    }

    csilk_json_t* res =
        csilk_db_query_param_json(db_pool, mf_sql_str(&list_qb), mf_sql_params(&list_qb));
    if (!res) {
        return -1;
    }

    int n = (int)csilk_json_array_size(res);
    if (n <= 0) {
        csilk_json_free(res);
        return 0;
    }

    mf_user_summary_t* items = calloc((size_t)n, sizeof(mf_user_summary_t));
    if (!items) {
        csilk_json_free(res);
        return -1;
    }

    for (int i = 0; i < n; i++) {
        const csilk_json_t* row = csilk_json_array_get(res, (size_t)i);
        items[i].id = db_get_int(row, "id");
        const char* s = csilk_json_get_string(row, "username");
        if (s) {
            snprintf(items[i].username, sizeof(items[i].username), "%s", s);
        }
        s = csilk_json_get_string(row, "role");
        snprintf(items[i].role, sizeof(items[i].role), "%s", (s && s[0]) ? s : "user");
        items[i].disabled = (db_get_bool(row, "disabled") != 0);
        items[i].totp_enabled = (db_get_bool(row, "totp_enabled") != 0);
        s = csilk_json_get_string(row, "oauth_provider");
        if (s) {
            snprintf(items[i].oauth_provider, sizeof(items[i].oauth_provider), "%s", s);
        }
        s = csilk_json_get_string(row, "created_at");
        if (s) {
            snprintf(items[i].created_at, sizeof(items[i].created_at), "%s", s);
        }
    }

    csilk_json_free(res);
    *out_items = items;
    *out_count = n;
    return 0;
}

int
mf_auth_repo_get_user_stats(csilk_db_pool_t* pool, mf_user_stats_t* out_stats)
{
    if (!pool || !out_stats) {
        return -1;
    }
    memset(out_stats, 0, sizeof(*out_stats));
    csilk_json_t* res = csilk_db_query_param_json(
        pool,
        "SELECT COUNT(*) AS total_users, "
        "SUM(CASE WHEN COALESCE(disabled, 0) = 0 THEN 1 ELSE 0 END) AS active_users, "
        "SUM(CASE WHEN COALESCE(role, 'user') = 'admin' THEN 1 ELSE 0 END) AS admin_users, "
        "SUM(CASE WHEN COALESCE(role, 'user') = 'admin' AND COALESCE(disabled, 0) = 0 THEN 1 ELSE "
        "0 END) AS active_admin_users, "
        "SUM(CASE WHEN COALESCE(disabled, 0) != 0 THEN 1 ELSE 0 END) AS disabled_users "
        "FROM users",
        (const char*[]){NULL});
    if (!res) {
        return -1;
    }
    if (csilk_json_array_size(res) > 0) {
        const csilk_json_t* row = csilk_json_array_get(res, 0);
        out_stats->total_users = db_get_int(row, "total_users");
        out_stats->active_users = db_get_int(row, "active_users");
        out_stats->admin_users = db_get_int(row, "admin_users");
        out_stats->active_admin_users = db_get_int(row, "active_admin_users");
        out_stats->disabled_users = db_get_int(row, "disabled_users");
    }
    csilk_json_free(res);
    return 0;
}

int
mf_auth_repo_update_role(csilk_db_pool_t* pool, int64_t user_id, const char* role)
{
    if (!pool || user_id <= 0 || !role ||
        (strcmp(role, "admin") != 0 && strcmp(role, "user") != 0)) {
        return -1;
    }
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE users SET role = ? WHERE id = ? RETURNING id",
        (const csilk_db_param_t[]){
            db_param_text(role), db_param_i64(user_id), csilk_db_params_end()});
    int ok = (res && csilk_json_array_size(res) > 0);
    if (res) {
        csilk_json_free(res);
    }
    return ok ? 0 : -1;
}

int
mf_auth_repo_set_disabled(csilk_db_pool_t* pool, int64_t user_id, bool disabled)
{
    if (!pool || user_id <= 0) {
        return -1;
    }
    const char*   val = disabled ? "1" : "0";
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE users SET disabled = ? WHERE id = ? RETURNING id",
        (const csilk_db_param_t[]){
            db_param_text(val), db_param_i64(user_id), csilk_db_params_end()});
    int ok = (res && csilk_json_array_size(res) > 0);
    if (res) {
        csilk_json_free(res);
    }
    return ok ? 0 : -1;
}

int
mf_auth_repo_count_active_admins(csilk_db_pool_t* pool)
{
    if (!pool) {
        return 0;
    }
    csilk_json_t* res = csilk_db_query_param_json(
        pool,
        "SELECT COUNT(*) AS cnt FROM users WHERE COALESCE(role, 'user') = 'admin' "
        "AND COALESCE(disabled, 0) = 0",
        (const char*[]){NULL});
    int cnt = 0;
    if (res && csilk_json_array_size(res) > 0) {
        cnt = (int)db_get_int(csilk_json_array_get(res, 0), "cnt");
    }
    if (res) {
        csilk_json_free(res);
    }
    return cnt;
}

int
mf_auth_repo_delete_user_cascade(csilk_db_pool_t* pool, int64_t user_id)
{
    /* pico-agent: user deletion cascade is a stub; business entity cleanup is extended by the host platform */
    (void)pool;
    (void)user_id;
    return 0;
}
