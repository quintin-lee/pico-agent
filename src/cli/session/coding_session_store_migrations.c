/**
 * @file coding_session_store_migrations.c
 * @brief Independent migration loader for the CLI/TUI sessions SQLite database.
 *
 * Uses its own SQL directory (sql/cli_sessions) and ledger table
 * (cli_store_schema_migrations); never touches the shared web migration chain.
 */

#include "cli/session/coding_session_store_internal.h"

#include "cli/session/coding_session_priv.h"
#include "common/db.h"
#include "common/db_params.h"
#include "csilk/core/primitives/hash.h"

#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int    version;
    char*  name;
    char*  path;
    char*  sql;
    char   checksum[65];
} cli_store_migration_t;

static bool
dir_exists(const char* path)
{
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool
resolve_migrations_dir(char* out, size_t cap)
{
    const char* env = getenv("PICO_AGENT_CLI_SESSIONS_MIGRATIONS_DIR");
    if (env && env[0] && dir_exists(env)) {
        return snprintf(out, cap, "%s", env) < (int)cap;
    }
    static const char* const candidates[] = {
        "sql/cli_sessions",
        "backend/sql/cli_sessions",
        "../sql/cli_sessions",
        "../../sql/cli_sessions",
        "../../backend/sql/cli_sessions",
        "../../../sql/cli_sessions",
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (dir_exists(candidates[i])) {
            return snprintf(out, cap, "%s", candidates[i]) < (int)cap;
        }
    }
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        char* slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
        }
        for (int depth = 0; depth < 8 && exe[0]; depth++) {
            char probe[PATH_MAX + 64];
            if (snprintf(probe, sizeof(probe), "%s/sql/cli_sessions", exe) < (int)sizeof(probe) &&
                dir_exists(probe)) {
                return snprintf(out, cap, "%s", probe) < (int)cap;
            }
            if (snprintf(probe, sizeof(probe), "%s/backend/sql/cli_sessions", exe) <
                    (int)sizeof(probe) &&
                dir_exists(probe)) {
                return snprintf(out, cap, "%s", probe) < (int)cap;
            }
            slash = strrchr(exe, '/');
            if (!slash || slash == exe) {
                break;
            }
            *slash = '\0';
        }
    }
    return false;
}

static void
sha256_hex(const char* data, size_t len, char out[65])
{
    csilk_sha256_ctx ctx;
    uint8_t          digest[32];
    csilk_sha256_init(&ctx);
    csilk_sha256_update(&ctx, (const uint8_t*)data, len);
    csilk_sha256_final(&ctx, digest);
    static const char* hex = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(digest); i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out[64] = '\0';
}

static bool
parse_migration_name(const char* filename, int* out_version, char* out_name, size_t name_cap)
{
    if (!filename || filename[0] != 'V') {
        return false;
    }
    const char* p = filename + 1;
    if (!isdigit((unsigned char)*p)) {
        return false;
    }
    long version = 0;
    while (isdigit((unsigned char)*p)) {
        version = version * 10 + (*p - '0');
        if (version > 999999) {
            return false;
        }
        p++;
    }
    if (version <= 0 || p[0] != '_' || p[1] != '_') {
        return false;
    }
    p += 2;
    size_t nlen = strlen(p);
    if (nlen <= 4 || strcmp(p + nlen - 4, ".sql") != 0) {
        return false;
    }
    size_t stem_len = nlen - 4;
    if (stem_len == 0 || stem_len >= name_cap) {
        return false;
    }
    memcpy(out_name, p, stem_len);
    out_name[stem_len] = '\0';
    *out_version = (int)version;
    return true;
}

static void
free_migrations(cli_store_migration_t* items, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        free(items[i].name);
        free(items[i].path);
        free(items[i].sql);
    }
    free(items);
}

static int
cmp_migration(const void* a, const void* b)
{
    const cli_store_migration_t* ma = (const cli_store_migration_t*)a;
    const cli_store_migration_t* mb = (const cli_store_migration_t*)b;
    return (ma->version > mb->version) - (ma->version < mb->version);
}

static int
discover_migrations(cli_store_migration_t** out_items, size_t* out_count)
{
    *out_items = NULL;
    *out_count = 0;
    char dir[PATH_MAX];
    if (!resolve_migrations_dir(dir, sizeof(dir))) {
        CSILK_LOG_E("cli session db: migrations directory sql/cli_sessions not found");
        return -1;
    }
    DIR* d = opendir(dir);
    if (!d) {
        CSILK_LOG_E("cli session db: failed to open migrations dir %s", dir);
        return -1;
    }
    cli_store_migration_t* items = NULL;
    size_t                  count = 0;
    size_t                  cap = 0;
    struct dirent*          ent;
    while ((ent = readdir(d)) != NULL) {
        int   version = 0;
        char  name[256];
        if (!parse_migration_name(ent->d_name, &version, name, sizeof(name))) {
            continue;
        }
        if (count >= cap) {
            size_t ncap = cap ? cap * 2 : 8;
            cli_store_migration_t* ni =
                (cli_store_migration_t*)realloc(items, ncap * sizeof(*ni));
            if (!ni) {
                free_migrations(items, count);
                closedir(d);
                return -1;
            }
            items = ni;
            cap = ncap;
        }
        memset(&items[count], 0, sizeof(items[count]));
        items[count].version = version;
        items[count].name = strdup(name);
        char path[PATH_MAX + 300];
        if (!items[count].name ||
            snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name) >= (int)sizeof(path)) {
            free_migrations(items, count + 1);
            closedir(d);
            return -1;
        }
        items[count].path = strdup(path);
        if (!items[count].path) {
            free_migrations(items, count + 1);
            closedir(d);
            return -1;
        }
        count++;
    }
    closedir(d);
    if (count == 0) {
        CSILK_LOG_E("cli session db: no migrations found in %s", dir);
        free_migrations(items, count);
        return -1;
    }
    qsort(items, count, sizeof(*items), cmp_migration);
    for (size_t i = 0; i < count; i++) {
        if (items[i].version != (int)(i + 1)) {
            CSILK_LOG_E("cli session db: migration versions must be contiguous from V001 (got V%03d at index %zu)",
                        items[i].version, i);
            free_migrations(items, count);
            return -1;
        }
        size_t len = 0;
        char*  sql = pico_cs_read_file_limited(items[i].path, 4 * 1024 * 1024, &len, NULL);
        if (!sql || len == 0) {
            free(sql);
            CSILK_LOG_E("cli session db: failed to read migration %s", items[i].path);
            free_migrations(items, count);
            return -1;
        }
        items[i].sql = sql;
        sha256_hex(sql, len, items[i].checksum);
    }
    *out_items = items;
    *out_count = count;
    return 0;
}

static int
ensure_ledger(csilk_db_pool_t* pool)
{
    const char* ddl =
        "CREATE TABLE IF NOT EXISTS cli_store_schema_migrations ("
        "version INTEGER PRIMARY KEY NOT NULL, "
        "name TEXT NOT NULL, "
        "checksum TEXT NOT NULL, "
        "applied_at INTEGER NOT NULL DEFAULT 0);";
    return csilk_db_exec(pool, ddl);
}

static int
apply_migration(csilk_db_pool_t* pool, const cli_store_migration_t* m)
{
    if (pico_cli_store_tx_begin(pool) != 0) {
        return -1;
    }
    if (csilk_db_exec(pool, m->sql) != 0) {
        CSILK_LOG_E("cli session db: migration V%03d (%s) failed", m->version, m->name);
        pico_cli_store_tx_rollback(pool);
        return -1;
    }
    csilk_db_param_t params[] = {
        db_param_i64(m->version),
        db_param_text(m->name),
        db_param_text(m->checksum),
        db_param_i64((int64_t)time(NULL)),
        csilk_db_params_end(),
    };
    if (csilk_db_exec_param_typed(
            pool,
            "INSERT INTO cli_store_schema_migrations (version, name, checksum, applied_at) "
            "VALUES (?, ?, ?, ?)",
            params) != 0) {
        pico_cli_store_tx_rollback(pool);
        return -1;
    }
    return pico_cli_store_tx_commit(pool);
}

int
pico_cli_store_run_migrations(csilk_db_pool_t* pool)
{
    if (!pool || ensure_ledger(pool) != 0) {
        return -1;
    }
    cli_store_migration_t* disk = NULL;
    size_t                 disk_count = 0;
    if (discover_migrations(&disk, &disk_count) != 0) {
        return -1;
    }
    csilk_db_param_t none[] = {csilk_db_params_end()};
    csilk_json_t*    rows = csilk_db_query_param_json_typed(
        pool,
        "SELECT version, name, checksum FROM cli_store_schema_migrations ORDER BY version ASC",
        none);
    if (!rows) {
        free_migrations(disk, disk_count);
        return -1;
    }
    size_t applied = csilk_json_array_size(rows);
    if (applied > disk_count) {
        CSILK_LOG_E("cli session db: ledger has more migrations (%zu) than disk (%zu)",
                    applied, disk_count);
        csilk_json_free(rows);
        free_migrations(disk, disk_count);
        return -1;
    }
    for (size_t i = 0; i < applied; i++) {
        const csilk_json_t* row = csilk_json_array_get(rows, i);
        int                 ver = (int)db_get_int(row, "version");
        const char*         name = csilk_json_get_string(row, "name");
        const char*         sum = csilk_json_get_string(row, "checksum");
        if (ver != disk[i].version || !name || strcmp(name, disk[i].name) != 0 || !sum ||
            strcmp(sum, disk[i].checksum) != 0) {
            CSILK_LOG_E("cli session db: migration ledger mismatch at V%03d (disk V%03d)",
                        ver, disk[i].version);
            csilk_json_free(rows);
            free_migrations(disk, disk_count);
            return -1;
        }
    }
    csilk_json_free(rows);
    for (size_t i = applied; i < disk_count; i++) {
        if (apply_migration(pool, &disk[i]) != 0) {
            free_migrations(disk, disk_count);
            return -1;
        }
        CSILK_LOG_I("cli session db: applied migration V%03d__%s", disk[i].version, disk[i].name);
    }
    free_migrations(disk, disk_count);
    return 0;
}
