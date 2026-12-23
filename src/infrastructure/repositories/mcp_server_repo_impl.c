#include "infrastructure/repositories/mcp_server_repo_impl.h"
#include "common/db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
copy_json_col(const csilk_json_t* r, const char* key, char* dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0) {
        return;
    }
    dst[0] = '\0';
    const char* s = csilk_json_get_string(r, key);
    if (s) {
        snprintf(dst, dst_sz, "%s", s);
        return;
    }
    const csilk_json_t* node = csilk_json_get(r, key);
    if (node && !csilk_json_is_null(node)) {
        char* ser = csilk_json_serialize(node, NULL);
        if (ser) {
            snprintf(dst, dst_sz, "%s", ser);
            free(ser);
        }
    }
}

/* Field mapping helper: populate mf_mcp_server_t from a query row */
static void
fill_server_from_row(const csilk_json_t* r, mf_mcp_server_t* s)
{
    s->id = db_get_int(r, "id");
    s->user_id = db_get_int(r, "user_id");
    const char* name = csilk_json_get_string(r, "name");
    strncpy(s->name, name ? name : "", sizeof(s->name) - 1);
    s->name[sizeof(s->name) - 1] = '\0';

    const char* transport = csilk_json_get_string(r, "transport");
    s->transport =
        (transport && strcmp(transport, "stdio") == 0) ? MCP_TRANSPORT_STDIO : MCP_TRANSPORT_HTTP;

    const char* url = csilk_json_get_string(r, "url");
    strncpy(s->url, url ? url : "", sizeof(s->url) - 1);
    s->url[sizeof(s->url) - 1] = '\0';

    const char* command = csilk_json_get_string(r, "command");
    strncpy(s->command, command ? command : "", sizeof(s->command) - 1);
    s->command[sizeof(s->command) - 1] = '\0';

    copy_json_col(r, "args", s->args_json, sizeof(s->args_json));
    copy_json_col(r, "env", s->env_json, sizeof(s->env_json));
    copy_json_col(r, "headers", s->headers_json, sizeof(s->headers_json));

    const char* secret_ref = csilk_json_get_string(r, "secret_ref");
    strncpy(s->secret_ref, secret_ref ? secret_ref : "", sizeof(s->secret_ref) - 1);
    s->secret_ref[sizeof(s->secret_ref) - 1] = '\0';

    s->enabled = db_get_bool(r, "enabled") != 0;
    s->timeout_ms = (int)db_get_int(r, "timeout_ms");

    const char* discovered_at = csilk_json_get_string(r, "discovered_at");
    strncpy(s->discovered_at, discovered_at ? discovered_at : "", sizeof(s->discovered_at) - 1);
    s->discovered_at[sizeof(s->discovered_at) - 1] = '\0';

    const char* created_at = csilk_json_get_string(r, "created_at");
    strncpy(s->created_at, created_at ? created_at : "", sizeof(s->created_at) - 1);
    s->created_at[sizeof(s->created_at) - 1] = '\0';

    const char* updated_at = csilk_json_get_string(r, "updated_at");
    strncpy(s->updated_at, updated_at ? updated_at : "", sizeof(s->updated_at) - 1);
    s->updated_at[sizeof(s->updated_at) - 1] = '\0';
}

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

    copy_json_col(r, "input_schema", t->input_schema, sizeof(t->input_schema));

    t->is_mutation = db_get_bool(r, "is_mutation") != 0;
    const char* risk_level = csilk_json_get_string(r, "risk_level");
    strncpy(t->risk_level, risk_level ? risk_level : "medium", sizeof(t->risk_level) - 1);
    t->risk_level[sizeof(t->risk_level) - 1] = '\0';

    const char* fetched_at = csilk_json_get_string(r, "fetched_at");
    strncpy(t->fetched_at, fetched_at ? fetched_at : "", sizeof(t->fetched_at) - 1);
    t->fetched_at[sizeof(t->fetched_at) - 1] = '\0';
}

int
mf_mcp_server_repo_list_paged(csilk_db_pool_t*  db_pool,
                              int64_t           user_id,
                              int64_t           page,
                              int64_t           page_size,
                              mf_mcp_server_t** out_list,
                              size_t*           out_count,
                              int64_t*          out_total)
{
    csilk_db_pool_t* pool = db_pool;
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

    if (out_total) {
        csilk_json_t* c_rows = csilk_db_query_param_json_typed(
            pool,
            "SELECT COUNT(*) AS cnt FROM mcp_server WHERE user_id=?",
            (const csilk_db_param_t[]){db_param_i64(user_id), csilk_db_params_end()});
        *out_total = (c_rows && csilk_json_array_size(c_rows) > 0)
                         ? db_get_int(csilk_json_array_get(c_rows, 0), "cnt")
                         : 0;
        if (c_rows) {
            csilk_json_free(c_rows);
        }
    }

    csilk_json_t* rows = csilk_db_query_param_json_typed(
        pool,
        "SELECT id, user_id, name, transport, url, command, "
        "CAST(args AS TEXT) AS args, CAST(env AS TEXT) AS env, "
        "CAST(headers AS TEXT) AS headers, secret_ref, enabled, timeout_ms, discovered_at, "
        "created_at, updated_at "
        "FROM mcp_server WHERE user_id=? ORDER BY name LIMIT ? OFFSET ?",
        (const csilk_db_param_t[]){db_param_i64(user_id),
                                   db_param_i64(page_size),
                                   db_param_i64(offset),
                                   csilk_db_params_end()});

    if (!rows) {
        *out_list = NULL;
        *out_count = 0;
        return -1;
    }

    size_t           n = csilk_json_array_size(rows);
    mf_mcp_server_t* list = n > 0 ? (mf_mcp_server_t*)calloc(n, sizeof(mf_mcp_server_t)) : NULL;
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* r = csilk_json_array_get(rows, i);
        fill_server_from_row(r, &list[i]);
    }
    csilk_json_free(rows);
    *out_list = list;
    *out_count = n;
    return 0;
}

int
mf_mcp_server_repo_list(csilk_db_pool_t*  db_pool,
                        int64_t           user_id,
                        mf_mcp_server_t** out_list,
                        size_t*           out_count)
{
    return mf_mcp_server_repo_list_paged(db_pool, user_id, 1, 500, out_list, out_count, NULL);
}

int
mf_mcp_server_repo_find_by_id(csilk_db_pool_t* db_pool,
                              int64_t          user_id,
                              int64_t          id,
                              mf_mcp_server_t* out)
{
    csilk_db_pool_t* pool = db_pool;
    csilk_json_t*    rows = csilk_db_query_param_json_typed(
        pool,
        "SELECT id, user_id, name, transport, url, command, "
           "CAST(args AS TEXT) AS args, CAST(env AS TEXT) AS env, "
           "CAST(headers AS TEXT) AS headers, secret_ref, enabled, timeout_ms, discovered_at, "
           "created_at, updated_at "
           "FROM mcp_server WHERE id=? AND user_id=?",
        (const csilk_db_param_t[]){db_param_i64(id), db_param_i64(user_id), csilk_db_params_end()});

    if (!rows) {
        return -1;
    }
    if (csilk_json_array_size(rows) == 0) {
        csilk_json_free(rows);
        return 1;
    }

    fill_server_from_row(csilk_json_array_get(rows, 0), out);
    csilk_json_free(rows);
    return 0;
}

int
mf_mcp_server_repo_create(csilk_db_pool_t*       db_pool,
                          int64_t                user_id,
                          const mf_mcp_server_t* s,
                          int64_t*               out_id)
{
    csilk_db_pool_t* pool = db_pool;
    const char*      transport = (s->transport == MCP_TRANSPORT_STDIO) ? "stdio" : "http";
    const char*      enabled = s->enabled ? "1" : "0";
    char             url[512] = "";
    char             command[512] = "";
    char             args_json[1024] = "{}";
    char             env_json[2048] = "{}";
    char             headers_json[2048] = "{}";
    char             secret_ref[128] = "";
    if (s->url[0]) {
        snprintf(url, sizeof(url), "%s", s->url);
    }
    if (s->command[0]) {
        snprintf(command, sizeof(command), "%s", s->command);
    }
    if (s->args_json[0]) {
        snprintf(args_json, sizeof(args_json), "%s", s->args_json);
    }
    if (s->env_json[0]) {
        snprintf(env_json, sizeof(env_json), "%s", s->env_json);
    }
    if (s->headers_json[0]) {
        snprintf(headers_json, sizeof(headers_json), "%s", s->headers_json);
    }
    if (s->secret_ref[0]) {
        snprintf(secret_ref, sizeof(secret_ref), "%s", s->secret_ref);
    }

    const char* insert_sql =
        db_is_postgres()
            ? "INSERT INTO mcp_server (user_id, name, transport, url, command, "
              "args, env, headers, secret_ref, enabled, timeout_ms) "
              "VALUES (?, ?, ?, ?, ?, CAST(? AS jsonb), CAST(? AS jsonb), CAST(? AS jsonb), ?, "
              "CAST(? AS boolean), ?) RETURNING id"
            : "INSERT INTO mcp_server (user_id, name, transport, url, command, "
              "args, env, headers, secret_ref, enabled, timeout_ms) "
              "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) RETURNING id";
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        insert_sql,
        (const csilk_db_param_t[]){db_param_i64(user_id),
                                   db_param_text(s->name),
                                   db_param_text(transport),
                                   db_param_text(url),
                                   db_param_text(command),
                                   db_param_text(args_json),
                                   db_param_text(env_json),
                                   db_param_text(headers_json),
                                   db_param_text(secret_ref),
                                   db_param_text(enabled),
                                   db_param_i64(s->timeout_ms > 0 ? s->timeout_ms : 30000),
                                   csilk_db_params_end()});

    if (!res || csilk_json_array_size(res) == 0) {
        if (res) {
            csilk_json_free(res);
        }
        return -1;
    }
    *out_id = db_get_int(csilk_json_array_get(res, 0), "id");
    csilk_json_free(res);
    return 0;
}

int
mf_mcp_server_repo_update(csilk_db_pool_t*       db_pool,
                          int64_t                user_id,
                          int64_t                id,
                          const mf_mcp_server_t* s)
{
    csilk_db_pool_t* pool = db_pool;
    const char*      transport = (s->transport == MCP_TRANSPORT_STDIO) ? "stdio" : "http";
    const char*      enabled = s->enabled ? "1" : "0";
    char url[512] = "", command[512] = "", args_json[1024] = "{}", env_json[2048] = "{}";
    char headers_json[2048] = "{}", secret_ref[128] = "";
    if (s->url[0]) {
        snprintf(url, sizeof(url), "%s", s->url);
    }
    if (s->command[0]) {
        snprintf(command, sizeof(command), "%s", s->command);
    }
    if (s->args_json[0]) {
        snprintf(args_json, sizeof(args_json), "%s", s->args_json);
    }
    if (s->env_json[0]) {
        snprintf(env_json, sizeof(env_json), "%s", s->env_json);
    }
    if (s->headers_json[0]) {
        snprintf(headers_json, sizeof(headers_json), "%s", s->headers_json);
    }
    if (s->secret_ref[0]) {
        snprintf(secret_ref, sizeof(secret_ref), "%s", s->secret_ref);
    }

    const char* update_sql =
        db_is_postgres() ? "UPDATE mcp_server SET name=?, transport=?, url=?, command=?, "
                           "args=CAST(? AS jsonb), env=CAST(? AS jsonb), headers=CAST(? AS jsonb), "
                           "secret_ref=?, enabled=CAST(? AS boolean), timeout_ms=?, "
                           "updated_at=CURRENT_TIMESTAMP WHERE id=? AND user_id=? RETURNING id"
                         : "UPDATE mcp_server SET name=?, transport=?, url=?, command=?, "
                           "args=?, env=?, headers=?, secret_ref=?, enabled=?, timeout_ms=?, "
                           "updated_at=CURRENT_TIMESTAMP WHERE id=? AND user_id=? RETURNING id";
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        update_sql,
        (const csilk_db_param_t[]){db_param_text(s->name),
                                   db_param_text(transport),
                                   db_param_text(url),
                                   db_param_text(command),
                                   db_param_text(args_json),
                                   db_param_text(env_json),
                                   db_param_text(headers_json),
                                   db_param_text(secret_ref),
                                   db_param_text(enabled),
                                   db_param_i64(s->timeout_ms > 0 ? s->timeout_ms : 30000),
                                   db_param_i64(id),
                                   db_param_i64(user_id),
                                   csilk_db_params_end()});

    int ok = (res && csilk_json_array_size(res) > 0) ? 0 : 1;
    if (res) {
        csilk_json_free(res);
    }
    return ok;
}

int
mf_mcp_server_repo_delete(csilk_db_pool_t* db_pool, int64_t user_id, int64_t id)
{
    csilk_db_pool_t* pool = db_pool;
    csilk_json_t*    res = csilk_db_query_param_json_typed(
        pool,
        "DELETE FROM mcp_server WHERE id=? AND user_id=? RETURNING id",
        (const csilk_db_param_t[]){db_param_i64(id), db_param_i64(user_id), csilk_db_params_end()});

    int ok = (res && csilk_json_array_size(res) > 0) ? 0 : 1;
    if (res) {
        csilk_json_free(res);
    }
    return ok;
}

int
mf_mcp_server_repo_touch_discovered(csilk_db_pool_t* db_pool, int64_t user_id, int64_t server_id)
{
    if (!db_pool || user_id <= 0 || server_id <= 0) {
        return -1;
    }
    csilk_db_pool_t* pool = db_pool;
    return csilk_db_exec_param_typed(pool,
                                     "UPDATE mcp_server SET discovered_at = CURRENT_TIMESTAMP, "
                                     "updated_at = CURRENT_TIMESTAMP WHERE id = ? AND user_id = ?",
                                     (const csilk_db_param_t[]){db_param_i64(server_id),
                                                                db_param_i64(user_id),
                                                                csilk_db_params_end()});
}

void
mf_mcp_server_repo_free_list(mf_mcp_server_t* list, size_t count)
{
    (void)count;
    free(list);
}

/* ---- mcp_server_tool cache operations ---- */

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
