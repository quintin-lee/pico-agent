/**
 * @file coding_session_store_memories.c
 * @brief CLI/workspace memories (cli_memories) in SQLite, replacing
 *        <pico_home>/memories/memories.json as the authoritative store.
 *
 * Preserves the legacy JSON backend semantics exactly: same-bucket dedup by
 * normalized content (the caller computes content_norm), 200-entry limit,
 * pinned-first / workspace-before-global / newest-updated ordering, and
 * mem_%08x id generation with collision retries.
 */

#include "cli/session/coding_session_store_internal.h"

#include "common/db.h"
#include "common/db_params.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int
pico_cli_store_memories_insert_item_locked(csilk_db_pool_t*              pool,
                                           const coding_memory_entry_t* e,
                                           const char*                   content_norm)
{
    if (!pool || !e || !e->id[0]) {
        return -1;
    }
    csilk_db_param_t params[] = {
        db_param_text(e->id),
        db_param_text(e->scope),
        db_param_text(e->workspace_root),
        db_param_text(e->category),
        db_param_text(e->content),
        db_param_text(content_norm ? content_norm : ""),
        db_param_i64(e->pinned ? 1 : 0),
        db_param_i64(e->created_at),
        db_param_i64(e->updated_at),
        csilk_db_params_end(),
    };
    return csilk_db_exec_param_typed(
        pool,
        "INSERT OR REPLACE INTO cli_memories (id, scope, workspace_key, category, content, "
        "content_norm, pinned, created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
        params) == 0
        ? 0
        : -1;
}

static bool
mem_id_exists_locked(csilk_db_pool_t* pool, const char* id)
{
    csilk_db_param_t params[] = {db_param_text(id), csilk_db_params_end()};
    csilk_json_t*    rows = csilk_db_query_param_json_typed(
        pool, "SELECT 1 AS x FROM cli_memories WHERE id = ?", params);
    bool exists = rows && csilk_json_array_size(rows) > 0;
    csilk_json_free(rows);
    return exists;
}

/* Same scheme as the legacy mem_generate_id: time^pid^seq based, 16 retries. */
static void
mem_generate_id_locked(csilk_db_pool_t* pool, char* out_id, size_t cap)
{
    static uint32_t s_seq = 0;
    s_seq++;
    unsigned int rnd =
        (unsigned int)time(NULL) ^ ((unsigned int)getpid() << 8) ^ (s_seq * 2654435761U);
    for (int attempt = 0; attempt < 16; attempt++) {
        snprintf(out_id, cap, "mem_%08x", rnd + (unsigned int)attempt);
        if (!mem_id_exists_locked(pool, out_id)) {
            return;
        }
    }
}

int
pico_cli_store_memories_save(const coding_memory_entry_t* in,
                             const char*                  content_norm,
                             char*                        out_id,
                             size_t                       id_cap)
{
    if (!in || !in->scope[0] || !in->content[0] || !content_norm) {
        return -1;
    }
    bool   is_global = strcmp(in->scope, "global") == 0;
    int64_t now = (int64_t)time(NULL);
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return -1;
    }
    int rc = -1;
    if (pico_cli_store_tx_begin(pool) != 0) {
        goto done;
    }
    /* Dedup: same bucket + equal normalized content updates in place. */
    char dup_sql[256];
    snprintf(dup_sql, sizeof(dup_sql),
             "SELECT id FROM cli_memories WHERE scope = '%s' AND %scontent_norm = ? LIMIT 1",
             is_global ? "global" : "workspace",
             is_global ? "" : "workspace_key = ? AND ");
    csilk_db_param_t dup_params[4];
    size_t dp = 0;
    if (!is_global) {
        dup_params[dp++] = db_param_text(in->workspace_root);
    }
    dup_params[dp++] = db_param_text(content_norm);
    dup_params[dp] = csilk_db_params_end();
    csilk_json_t* dup_rows = csilk_db_query_param_json_typed(pool, dup_sql, dup_params);
    if (!dup_rows) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    if (csilk_json_array_size(dup_rows) > 0) {
        char dup_id[32] = {0};
        const char* dup_src = csilk_json_get_string(csilk_json_array_get(dup_rows, 0), "id");
        if (dup_src) {
            snprintf(dup_id, sizeof(dup_id), "%s", dup_src);
        }
        csilk_json_free(dup_rows);
        if (!dup_id[0]) {
            pico_cli_store_tx_rollback(pool);
            goto done;
        }
        csilk_db_param_t upd[] = {
            db_param_text(in->category),
            db_param_text(in->content),
            db_param_i64(in->pinned ? 1 : 0),
            db_param_i64(now),
            db_param_i64(now),
            db_param_text(dup_id),
            csilk_db_params_end(),
        };
        if (csilk_db_exec_param_typed(
                pool,
                "UPDATE cli_memories SET category = ?, content = ?, "
                "pinned = MAX(pinned, ?), "
                "created_at = CASE WHEN created_at > 0 THEN created_at ELSE ? END, "
                "updated_at = ? WHERE id = ?",
                upd) != 0) {
            pico_cli_store_tx_rollback(pool);
            goto done;
        }
        if (out_id && id_cap > 0) {
            snprintf(out_id, id_cap, "%s", dup_id);
        }
        rc = pico_cli_store_tx_commit(pool);
        goto done;
    }
    csilk_json_free(dup_rows);

    /* Limit check (total entries, matching the legacy backend). */
    const csilk_db_param_t no_params[] = {csilk_db_params_end()};
    csilk_json_t* cnt_rows = csilk_db_query_param_json_typed(
        pool, "SELECT COUNT(*) AS n FROM cli_memories", no_params);
    if (!cnt_rows) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    int64_t total = csilk_json_array_size(cnt_rows) > 0
                        ? db_get_int(csilk_json_array_get(cnt_rows, 0), "n")
                        : 0;
    csilk_json_free(cnt_rows);
    if (total >= CODING_MEMORY_MAX_ENTRIES) {
        pico_cli_store_tx_rollback(pool);
        rc = 1;
        goto done;
    }

    coding_memory_entry_t entry = *in;
    mem_generate_id_locked(pool, entry.id, sizeof(entry.id));
    if (!entry.id[0]) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    entry.created_at = now;
    entry.updated_at = now;
    if (pico_cli_store_memories_insert_item_locked(pool, &entry, content_norm) != 0) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    if (out_id && id_cap > 0) {
        snprintf(out_id, id_cap, "%s", entry.id);
    }
    rc = pico_cli_store_tx_commit(pool);
done:
    pico_cli_store_unlock();
    return rc == 0 ? 0 : (rc == 1 ? 1 : -1);
}

int
pico_cli_store_memories_list(const char*            ws_key,
                             bool                   include_global,
                             coding_memory_entry_t* out_items,
                             size_t                 max_items,
                             size_t*                out_count)
{
    if (out_count) {
        *out_count = 0;
    }
    const char* key = (ws_key && ws_key[0]) ? ws_key : "";
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return 0; /* legacy backend also reports empty on failure */
    }
    csilk_db_param_t params[] = {
        db_param_i64(include_global ? 1 : 0),
        db_param_text(key),
        db_param_text(key),
        csilk_db_params_end(),
    };
    csilk_json_t* rows = csilk_db_query_param_json_typed(
        pool,
        "SELECT id, scope, workspace_key, category, content, pinned, created_at, updated_at "
        "FROM cli_memories "
        "WHERE (scope = 'global' AND ? = 1) "
        "OR (scope <> 'global' AND (? = '' OR workspace_key = ?)) "
        "ORDER BY pinned DESC, CASE WHEN scope = 'global' THEN 1 ELSE 0 END ASC, "
        "updated_at DESC, id ASC",
        params);
    if (!rows) {
        pico_cli_store_unlock();
        return 0;
    }
    size_t n = csilk_json_array_size(rows);
    size_t take = (out_items && max_items > 0) ? (n < max_items ? n : max_items) : 0;
    for (size_t i = 0; i < take; i++) {
        const csilk_json_t* r = csilk_json_array_get(rows, i);
        memset(&out_items[i], 0, sizeof(out_items[i]));
        const char* s = csilk_json_get_string(r, "id");
        if (s) {
            snprintf(out_items[i].id, sizeof(out_items[i].id), "%s", s);
        }
        s = csilk_json_get_string(r, "scope");
        snprintf(out_items[i].scope, sizeof(out_items[i].scope), "%s", (s && s[0]) ? s : "workspace");
        s = csilk_json_get_string(r, "workspace_key");
        if (s) {
            snprintf(out_items[i].workspace_root, sizeof(out_items[i].workspace_root), "%s", s);
        }
        s = csilk_json_get_string(r, "category");
        snprintf(out_items[i].category, sizeof(out_items[i].category), "%s", (s && s[0]) ? s : "general");
        s = csilk_json_get_string(r, "content");
        if (s) {
            snprintf(out_items[i].content, sizeof(out_items[i].content), "%s", s);
        }
        out_items[i].pinned = db_get_bool(r, "pinned");
        out_items[i].created_at = db_get_int(r, "created_at");
        out_items[i].updated_at = db_get_int(r, "updated_at");
    }
    csilk_json_free(rows);
    pico_cli_store_unlock();
    if (out_count) {
        *out_count = out_items ? take : n;
    }
    return 0;
}

int
pico_cli_store_memories_delete(const char* id)
{
    if (!id || !id[0]) {
        return -1;
    }
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return -1;
    }
    int rc = -1;
    if (pico_cli_store_tx_begin(pool) != 0) {
        goto done;
    }
    csilk_db_param_t find[] = {db_param_text(id), csilk_db_params_end()};
    csilk_json_t*    rows = csilk_db_query_param_json_typed(
        pool, "SELECT 1 AS x FROM cli_memories WHERE id = ?", find);
    if (!rows) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    bool found = csilk_json_array_size(rows) > 0;
    csilk_json_free(rows);
    if (!found) {
        pico_cli_store_tx_rollback(pool);
        rc = 1;
        goto done;
    }
    if (csilk_db_exec_param_typed(pool, "DELETE FROM cli_memories WHERE id = ?", find) != 0) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    rc = pico_cli_store_tx_commit(pool);
done:
    pico_cli_store_unlock();
    return rc == 0 ? 0 : (rc == 1 ? 1 : -1);
}

int
pico_cli_store_memories_clear(const char* ws_key, bool include_global, size_t* out_removed)
{
    if (out_removed) {
        *out_removed = 0;
    }
    const char* key = (ws_key && ws_key[0]) ? ws_key : "";
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return -1;
    }
    int rc = -1;
    if (pico_cli_store_tx_begin(pool) != 0) {
        goto done;
    }
    const char* filter =
        "(scope = 'global' AND ? = 1) OR (scope <> 'global' AND (? = '' OR workspace_key = ?))";
    char cnt_sql[512];
    snprintf(cnt_sql, sizeof(cnt_sql), "SELECT COUNT(*) AS n FROM cli_memories WHERE %s", filter);
    csilk_db_param_t params[] = {
        db_param_i64(include_global ? 1 : 0), db_param_text(key), db_param_text(key),
        csilk_db_params_end(),
    };
    csilk_json_t* cnt_rows = csilk_db_query_param_json_typed(pool, cnt_sql, params);
    if (!cnt_rows) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    int64_t removed = csilk_json_array_size(cnt_rows) > 0
                          ? db_get_int(csilk_json_array_get(cnt_rows, 0), "n")
                          : 0;
    csilk_json_free(cnt_rows);
    if (removed > 0) {
        char del_sql[512];
        snprintf(del_sql, sizeof(del_sql), "DELETE FROM cli_memories WHERE %s", filter);
        if (csilk_db_exec_param_typed(pool, del_sql, params) != 0) {
            pico_cli_store_tx_rollback(pool);
            goto done;
        }
    }
    if (pico_cli_store_tx_commit(pool) != 0) {
        goto done;
    }
    if (out_removed) {
        *out_removed = (size_t)removed;
    }
    rc = 0;
done:
    pico_cli_store_unlock();
    return rc;
}
