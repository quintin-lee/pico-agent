#include "infrastructure/repositories/mcp_server_repo_impl_priv.h"
#include "common/db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
fill_tool_from_row(const csilk_json_t* r, mf_mcp_server_tool_t* t)
{
    t->id = db_get_int(r, "id");
    t->server_id = db_get_int(r, "server_id");
    t->user_id = db_get_int(r, "user_id");
    const char* tool_name = csilk_json_get_string(r, "tool_name");
    strncpy(t->tool_name, tool_name ? tool_name : "", sizeof(t->tool_name) - 1);
    t->tool_name[sizeof(t->tool_name) - 1] = '\0';

    const char* qualified_name = csilk_json_get_string(r, "qualified_name");
    strncpy(t->qualified_name, qualified_name ? qualified_name : "", sizeof(t->qualified_name) - 1);
    t->qualified_name[sizeof(t->qualified_name) - 1] = '\0';

    const char* description = csilk_json_get_string(r, "description");
    strncpy(t->description, description ? description : "", sizeof(t->description) - 1);
    t->description[sizeof(t->description) - 1] = '\0';

    mcp_server_repo_impl_priv_copy_json_col(r, "input_schema", t->input_schema, sizeof(t->input_schema));

    t->is_mutation = db_get_bool(r, "is_mutation") != 0;
    const char* risk_level = csilk_json_get_string(r, "risk_level");
    strncpy(t->risk_level, risk_level ? risk_level : "medium", sizeof(t->risk_level) - 1);
    t->risk_level[sizeof(t->risk_level) - 1] = '\0';

    const char* fetched_at = csilk_json_get_string(r, "fetched_at");
    strncpy(t->fetched_at, fetched_at ? fetched_at : "", sizeof(t->fetched_at) - 1);
    t->fetched_at[sizeof(t->fetched_at) - 1] = '\0';
}

int
mf_mcp_server_tool_repo_load(csilk_db_pool_t*       db_pool,
                             int64_t                user_id,
                             int64_t                server_id,
                             mf_mcp_server_tool_t** out_list,
                             size_t*                out_count)
{
    csilk_db_pool_t* pool = db_pool;
    const char*      load_sql =
        db_is_postgres()
                 ? "SELECT id, server_id, user_id, tool_name, qualified_name, description, "
                   "CAST(input_schema AS TEXT) AS input_schema, is_mutation, risk_level, "
                   "to_char(fetched_at AT TIME ZONE 'UTC', 'YYYY-MM-DD HH24:MI:SS') AS fetched_at "
                   "FROM mcp_server_tool WHERE user_id=? AND server_id=? ORDER BY tool_name"
                 : "SELECT id, server_id, user_id, tool_name, qualified_name, description, "
                   "input_schema, is_mutation, risk_level, fetched_at "
                   "FROM mcp_server_tool WHERE user_id=? AND server_id=? ORDER BY tool_name";
    csilk_json_t* rows = csilk_db_query_param_json_typed(
        pool,
        load_sql,
        (const csilk_db_param_t[]){
            db_param_i64(user_id), db_param_i64(server_id), csilk_db_params_end()});

    if (!rows) {
        *out_list = NULL;
        *out_count = 0;
        return -1;
    }

    size_t                n = csilk_json_array_size(rows);
    mf_mcp_server_tool_t* list =
        n > 0 ? (mf_mcp_server_tool_t*)calloc(n, sizeof(mf_mcp_server_tool_t)) : NULL;
    if (n > 0 && !list) {
        csilk_json_free(rows);
        *out_list = NULL;
        *out_count = 0;
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* r = csilk_json_array_get(rows, i);
        fill_tool_from_row(r, &list[i]);
    }
    csilk_json_free(rows);
    *out_list = list;
    *out_count = n;
    return 0;
}

int
mf_mcp_server_tool_repo_upsert(csilk_db_pool_t*            db_pool,
                               int64_t                     user_id,
                               int64_t                     server_id,
                               const mf_mcp_server_tool_t* tools,
                               size_t                      count)
{
    csilk_db_pool_t* pool = db_pool;
    db_tx_scope_t    scope;
    if (db_tx_scope_begin(pool, "mf_mcp_tools_refresh", &scope) != 0) {
        return -1;
    }

    /* Delete old cache first */
    if (csilk_db_exec_param_typed(pool,
                                  "DELETE FROM mcp_server_tool WHERE user_id=? AND server_id=?",
                                  (const csilk_db_param_t[]){db_param_i64(user_id),
                                                             db_param_i64(server_id),
                                                             csilk_db_params_end()}) != 0) {
        db_tx_scope_rollback(pool, &scope);
        return -1;
    }

    time_t    now = time(NULL);
    struct tm tm_utc;
    gmtime_r(&now, &tm_utc);
    char utc_now[32];
    strftime(utc_now, sizeof(utc_now), "%Y-%m-%d %H:%M:%S", &tm_utc);

    const char* tool_ins_sql =
        db_is_postgres() ? "INSERT INTO mcp_server_tool "
                           "(user_id, server_id, tool_name, qualified_name, description, "
                           "input_schema, is_mutation, risk_level, fetched_at) "
                           "VALUES (?, ?, ?, ?, ?, CAST(? AS jsonb), CAST(? AS boolean), ?, "
                           "CAST(? AS timestamptz))"
                         : "INSERT INTO mcp_server_tool "
                           "(user_id, server_id, tool_name, qualified_name, description, "
                           "input_schema, is_mutation, risk_level, fetched_at) "
                           "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)";

    for (size_t i = 0; i < count; i++) {
        const mf_mcp_server_tool_t* t = &tools[i];
        const char*                 is_mutation = t->is_mutation ? "1" : "0";
        const char*                 risk_level = t->risk_level[0] ? t->risk_level : "medium";
        const char*                 fetched_str = t->fetched_at[0] ? t->fetched_at : utc_now;
        /* Pass "" for empty values (NULL terminates the argument array; input_schema is NOT NULL so fallback to "{}") */
        char desc_buf[512] = "";
        char schema_buf[MF_MCP_TOOL_SCHEMA_MAX] = "{}";
        if (t->description[0]) {
            snprintf(desc_buf, sizeof(desc_buf), "%s", t->description);
        }
        if (t->input_schema[0]) {
            snprintf(schema_buf, sizeof(schema_buf), "%s", t->input_schema);
        }

        if (csilk_db_exec_param_typed(pool,
                                      tool_ins_sql,
                                      (const csilk_db_param_t[]){db_param_i64(user_id),
                                                                 db_param_i64(server_id),
                                                                 db_param_text(t->tool_name),
                                                                 db_param_text(t->qualified_name),
                                                                 db_param_text(desc_buf),
                                                                 db_param_text(schema_buf),
                                                                 db_param_text(is_mutation),
                                                                 db_param_text(risk_level),
                                                                 db_param_text(fetched_str),
                                                                 csilk_db_params_end()}) != 0) {
            db_tx_scope_rollback(pool, &scope);
            return -1;
        }
    }
    if (db_tx_scope_commit(pool, &scope) != 0) {
        db_tx_scope_rollback(pool, &scope);
        return -1;
    }
    return 0;
}

int
mf_mcp_server_tool_repo_load_for_user(csilk_db_pool_t*       db_pool,
                                      int64_t                user_id,
                                      mf_mcp_server_tool_t** out_list,
                                      size_t*                out_count)
{
    csilk_db_pool_t* pool = db_pool;
    const char*      user_tools_sql =
        db_is_postgres()
                 ? "SELECT t.id, t.server_id, t.user_id, t.tool_name, t.qualified_name, t.description, "
                   "CAST(t.input_schema AS TEXT) AS input_schema, t.is_mutation, t.risk_level, "
                   "to_char(t.fetched_at AT TIME ZONE 'UTC', 'YYYY-MM-DD HH24:MI:SS') AS fetched_at "
                   "FROM mcp_server_tool t JOIN mcp_server s ON t.server_id = s.id "
                   "WHERE t.user_id=? AND s.enabled = TRUE ORDER BY t.qualified_name"
                 : "SELECT t.id, t.server_id, t.user_id, t.tool_name, t.qualified_name, t.description, "
                   "t.input_schema, t.is_mutation, t.risk_level, t.fetched_at "
                   "FROM mcp_server_tool t JOIN mcp_server s ON t.server_id = s.id "
                   "WHERE t.user_id=? AND s.enabled = TRUE ORDER BY t.qualified_name";
    csilk_json_t* rows = csilk_db_query_param_json_typed(
        pool,
        user_tools_sql,
        (const csilk_db_param_t[]){db_param_i64(user_id), csilk_db_params_end()});

    if (!rows) {
        *out_list = NULL;
        *out_count = 0;
        return -1;
    }

    size_t                n = csilk_json_array_size(rows);
    mf_mcp_server_tool_t* list =
        n > 0 ? (mf_mcp_server_tool_t*)calloc(n, sizeof(mf_mcp_server_tool_t)) : NULL;
    if (n > 0 && !list) {
        csilk_json_free(rows);
        *out_list = NULL;
        *out_count = 0;
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* r = csilk_json_array_get(rows, i);
        fill_tool_from_row(r, &list[i]);
    }
    csilk_json_free(rows);
    *out_list = list;
    *out_count = n;
    return 0;
}

void
mf_mcp_server_tool_repo_free_list(mf_mcp_server_tool_t* list, size_t count)
{
    (void)count;
    free(list);
}

int
mf_mcp_server_tool_repo_counts_for_user(csilk_db_pool_t*      db_pool,
                                        int64_t               user_id,
                                        mf_mcp_tool_count_t** out_pairs,
                                        size_t*               out_count)
{
    csilk_db_pool_t* pool = db_pool;
    csilk_json_t*    rows = csilk_db_query_param_json_typed(
        pool,
        "SELECT server_id, COUNT(*) AS cnt FROM mcp_server_tool WHERE user_id=? GROUP BY server_id",
        (const csilk_db_param_t[]){db_param_i64(user_id), csilk_db_params_end()});

    if (!rows) {
        if (out_pairs) {
            *out_pairs = NULL;
        }
        if (out_count) {
            *out_count = 0;
        }
        return -1;
    }

    size_t               n = csilk_json_array_size(rows);
    mf_mcp_tool_count_t* pairs =
        n > 0 ? (mf_mcp_tool_count_t*)calloc(n, sizeof(mf_mcp_tool_count_t)) : NULL;
    for (size_t i = 0; i < n && pairs; i++) {
        csilk_json_t* r = csilk_json_array_get(rows, i);
        pairs[i].server_id = db_get_int(r, "server_id");
        pairs[i].count = (size_t)db_get_num(r, "cnt");
    }
    csilk_json_free(rows);

    if (out_pairs) {
        *out_pairs = pairs;
    }
    if (out_count) {
        *out_count = n;
    }
    return 0;
}

void
mf_mcp_tool_counts_free(mf_mcp_tool_count_t* pairs, size_t count)
{
    (void)count;
    free(pairs);
}
