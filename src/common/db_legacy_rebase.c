/**
 * @file db_legacy_rebase.c
 * @brief Automatic in-process rebase for pre-consolidation V001..V020 SQLite databases
 */
#include "db.h"
#include "db_legacy_rebase_sql.h"
#include "csilk/csilk.h"
#include "csilk/drivers/db/migration.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool
sqlite_table_exists(csilk_db_pool_t* pool, const char* name)
{
    csilk_json_t* res = csilk_db_query_param_json(
        pool,
        "SELECT 1 FROM sqlite_master WHERE type='table' AND name = ?;",
        (const char*[]){name, NULL});
    bool exists = (res && csilk_json_is_array(res) && csilk_json_array_size(res) > 0);
    if (res) {
        csilk_json_free(res);
    }
    return exists;
}

static bool
sqlite_column_exists(csilk_db_pool_t* pool, const char* table, const char* col)
{
    char sql[128];
    snprintf(sql, sizeof(sql), "SELECT 1 FROM pragma_table_info('%s') WHERE name = ?;", table);
    csilk_json_t* res = csilk_db_query_param_json(pool, sql, (const char*[]){col, NULL});
    bool          exists = (res && csilk_json_is_array(res) && csilk_json_array_size(res) > 0);
    if (res) {
        csilk_json_free(res);
    }
    return exists;
}

static bool
sqlite_skills_has_finance_default(csilk_db_pool_t* pool)
{
    csilk_json_t* res = csilk_db_query_json(
        pool, "SELECT COALESCE(sql, '') AS ddl FROM sqlite_master WHERE type='table' AND name='ai_skills';");
    bool matched = false;
    if (res && csilk_json_is_array(res) && csilk_json_array_size(res) > 0) {
        const csilk_json_t* row = csilk_json_array_get(res, 0);
        const char*         ddl = row ? csilk_json_get_string(row, "ddl") : NULL;
        if (ddl && strstr(ddl, "DEFAULT 'finance'") != NULL) {
            matched = true;
        }
    }
    if (res) {
        csilk_json_free(res);
    }
    return matched;
}

static bool
is_legacy_sqlite_ledger(csilk_db_pool_t* pool, int64_t* out_max_ver)
{
    if (out_max_ver) {
        *out_max_ver = 0;
    }
    if (!sqlite_table_exists(pool, "schema_migrations")) {
        return false;
    }

    csilk_json_t* rows = csilk_db_query_json(
        pool, "SELECT version, name FROM schema_migrations ORDER BY version ASC;");
    if (!rows || !csilk_json_is_array(rows)) {
        if (rows) {
            csilk_json_free(rows);
        }
        return false;
    }

    size_t  n = csilk_json_array_size(rows);
    bool    saw_v1_initial_auth = false;
    bool    valid = (n > 0);
    int64_t max_ver = 0;

    for (size_t i = 0; i < n && valid; i++) {
        const csilk_json_t* row = csilk_json_array_get(rows, i);
        int64_t             ver = row ? db_get_int(row, "version") : -1;
        const char*         name = row ? csilk_json_get_string(row, "name") : NULL;
        if (!name || ver < 1 || ver > 20 || strcmp(name, k_legacy_migration_names[ver - 1]) != 0) {
            valid = false;
            break;
        }
        if (ver == 1 && strcmp(name, "initial_auth") == 0) {
            saw_v1_initial_auth = true;
        }
        if (ver > max_ver) {
            max_ver = ver;
        }
    }

    csilk_json_free(rows);
    if (!valid || !saw_v1_initial_auth) {
        return false;
    }
    if (out_max_ver) {
        *out_max_ver = max_ver;
    }
    return true;
}

static char*
read_text_file(const char* filepath)
{
    FILE* f = fopen(filepath, "rb");
    if (!f) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long len = ftell(f);
    if (len < 0 || (unsigned long)len > (unsigned long)(16 * 1024 * 1024)) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }

    size_t fsz = (size_t)len;
    char*  buf = malloc(fsz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t nread = fread(buf, 1, fsz, f);
    if (ferror(f)) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    buf[nread] = '\0';
    return buf;
}

int
db_try_rebase_legacy_sqlite_baseline(csilk_db_pool_t* pool, csilk_migration_engine_t* engine)
{
    if (!pool || !engine || db_is_postgres()) {
        return 0;
    }

    int64_t max_ver = 0;
    if (!is_legacy_sqlite_ledger(pool, &max_ver)) {
        return 0;
    }

    csilk_migration_item_t* items = NULL;
    int                     item_count = 0;
    if (csilk_migration_discover(engine, &items, &item_count) != 0) {
        return 0;
    }

    int v1_idx = -1;
    for (int i = 0; i < item_count; i++) {
        if (items[i].version == 1 && strcmp(items[i].name, "baseline") == 0) {
            v1_idx = i;
            break;
        }
    }
    if (v1_idx < 0) {
        free(items);
        return 0;
    }

    char  baseline_ck[65];
    char* baseline_sql = read_text_file(items[v1_idx].filepath);
    memcpy(baseline_ck, items[v1_idx].checksum, sizeof(baseline_ck));
    baseline_ck[64] = '\0';
    free(items);
    if (!baseline_sql) {
        CSILK_LOG_E("Failed to read consolidated baseline SQL for legacy SQLite rebase");
        return -1;
    }

    /* PRAGMA foreign_keys must be toggled outside the transaction in SQLite. */
    if (csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_FOREIGN_KEYS, "OFF") != 0) {
        free(baseline_sql);
        return -1;
    }

    if (csilk_db_exec(pool, "BEGIN IMMEDIATE;") != 0) {
        (void)csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_FOREIGN_KEYS, "ON");
        free(baseline_sql);
        return -1;
    }

    if (!is_legacy_sqlite_ledger(pool, &max_ver)) {
        (void)csilk_db_exec(pool, "COMMIT;");
        (void)csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_FOREIGN_KEYS, "ON");
        free(baseline_sql);
        return 0;
    }

    size_t alter_count = sizeof(k_legacy_alter_cols) / sizeof(k_legacy_alter_cols[0]);
    for (size_t i = 0; i < alter_count; i++) {
        const legacy_alter_col_t* col = &k_legacy_alter_cols[i];
        if (!sqlite_table_exists(pool, col->table) ||
            sqlite_column_exists(pool, col->table, col->column)) {
            continue;
        }
        if (csilk_db_exec(pool, col->sql) != 0) {
            goto rollback;
        }
        if (strcmp(col->table, "users") == 0 && strcmp(col->column, "role") == 0) {
            if (csilk_db_exec(pool,
                              "UPDATE users SET role = 'admin' "
                              "WHERE id = (SELECT MIN(id) FROM users) "
                              "AND NOT EXISTS (SELECT 1 FROM users WHERE role = 'admin');") != 0) {
                goto rollback;
            }
        }
    }

    if (csilk_db_exec(pool, baseline_sql) != 0) {
        goto rollback;
    }
    if (sqlite_column_exists(pool, "ai_user_memories", "ledger_id") &&
        csilk_db_exec(pool, k_legacy_rebuild_memories_sql) != 0) {
        goto rollback;
    }
    if (sqlite_column_exists(pool, "async_tasks", "ledger_id") &&
        csilk_db_exec(pool, k_legacy_rebuild_tasks_sql) != 0) {
        goto rollback;
    }
    if (sqlite_skills_has_finance_default(pool) &&
        csilk_db_exec(pool, k_legacy_rebuild_skills_sql) != 0) {
        goto rollback;
    }
    if (csilk_db_exec(pool,
                      "UPDATE ai_skills SET category = 'general' "
                      "WHERE category IN ('finance', 'investment', 'expense', 'tax');") != 0) {
        goto rollback;
    }
    if (csilk_db_exec(pool, "DELETE FROM schema_migrations;") != 0) {
        goto rollback;
    }
    if (csilk_db_exec_param(
            pool,
            "INSERT INTO schema_migrations "
            "(version, name, checksum, applied_at, execution_time_ms, execution_time) "
            "VALUES (1, 'baseline', ?, CURRENT_TIMESTAMP, 0, 0);",
            (const char*[]){baseline_ck, NULL}) != 0) {
        goto rollback;
    }
    if (csilk_db_exec(pool, "COMMIT;") != 0) {
        goto rollback;
    }

    (void)csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_FOREIGN_KEYS, "ON");
    free(baseline_sql);
    CSILK_LOG_I("Auto-rebased legacy V001..V%03lld SQLite database onto consolidated V001 baseline",
                (long long)max_ver);
    fprintf(stderr,
            "[migration] Auto-rebased legacy V001..V%03lld SQLite database onto consolidated V001 "
            "baseline\n",
            (long long)max_ver);
    fflush(stderr);
    return 0;

rollback:
    (void)csilk_db_exec(pool, "ROLLBACK;");
    (void)csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_FOREIGN_KEYS, "ON");
    free(baseline_sql);
    CSILK_LOG_E("Legacy SQLite rebase transaction failed and was rolled back");
    return -1;
}
