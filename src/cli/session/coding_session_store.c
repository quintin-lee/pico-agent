/**
 * @file coding_session_store.c
 * @brief Lifecycle for the dedicated CLI/TUI SQLite session store.
 *
 * The store opens its own private SQLite pool (never the shared web/serve pool)
 * and runs the independent sql/cli_sessions migration chain with its own ledger.
 */

#include "cli/session/coding_session_store_internal.h"

#include "cli/session/coding_session_priv.h"
#include "csilk/drivers/db.h"
#include "infrastructure/config/secret.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static pthread_mutex_t   g_cli_lock = PTHREAD_MUTEX_INITIALIZER;
static csilk_db_pool_t*  g_cli_pool = NULL;
static bool              g_cli_open_attempted = false;

void
pico_cli_store_lock(void)
{
    (void)pthread_mutex_lock(&g_cli_lock);
}

void
pico_cli_store_unlock(void)
{
    (void)pthread_mutex_unlock(&g_cli_lock);
}

static bool
store_dsn(char* out, size_t cap)
{
    char        env_buf[PATH_MAX + 16];
    const char* env_dsn = config_secret_get("CLI_SESSIONS_DSN", env_buf, sizeof(env_buf));
    if (env_dsn && env_dsn[0]) {
        return snprintf(out, cap, "%s", env_dsn) < (int)cap;
    }
    char dir[PATH_MAX];
    if (!pico_cs_get_session_dir(dir, sizeof(dir))) {
        return false;
    }
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/') {
        dir[--n] = '\0';
    }
    char* slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
    } else if (slash == dir) {
        snprintf(dir, sizeof(dir), "/");
    } else {
        snprintf(dir, sizeof(dir), ".");
    }
    if (strcmp(dir, "/") == 0) {
        return snprintf(out, cap, "/sessions.db") < (int)cap;
    }
    return snprintf(out, cap, "%s/sessions.db", dir) < (int)cap;
}

static void
store_chmod_files(const char* dsn)
{
    if (!dsn || !dsn[0] || dsn[0] == ':' || strncmp(dsn, "file:", 5) == 0) {
        return;
    }
    (void)chmod(dsn, 0600);
    char sidecar[PATH_MAX + 24];
    static const char* const suffixes[] = {"-wal", "-shm"};
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        if (snprintf(sidecar, sizeof(sidecar), "%s%s", dsn, suffixes[i]) < (int)sizeof(sidecar)) {
            (void)chmod(sidecar, 0600);
        }
    }
}

csilk_db_pool_t*
pico_cli_store_open_locked(void)
{
    if (g_cli_open_attempted) {
        return g_cli_pool;
    }
    g_cli_open_attempted = true;
    char dsn[PATH_MAX + 16];
    if (!store_dsn(dsn, sizeof(dsn))) {
        CSILK_LOG_E("cli session db: failed to resolve sessions.db path");
        return NULL;
    }
    char parent[PATH_MAX + 16];
    snprintf(parent, sizeof(parent), "%s", dsn);
    char* slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = '\0';
        if (pico_cs_ensure_dir_recursive(parent, 0700) != 0) {
            CSILK_LOG_E("cli session db: failed to create dir %s", parent);
            return NULL;
        }
    }
    csilk_db_init();
    csilk_db_pool_t* pool = csilk_db_pool_new_ex("sqlite", dsn, 1);
    if (!pool) {
        CSILK_LOG_E("cli session db: failed to open database at %s", dsn);
        fprintf(stderr, "cli session db: failed to open %s; falling back to legacy JSON sessions\n", dsn);
        return NULL;
    }
    (void)csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_JOURNAL_MODE, "WAL");
    (void)csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_BUSY_TIMEOUT, "5000");
    (void)csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_SYNCHRONOUS, "NORMAL");
    (void)csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_FOREIGN_KEYS, "ON");
    store_chmod_files(dsn);
    if (pico_cli_store_run_migrations(pool) != 0) {
        fprintf(stderr, "cli session db: schema migration failed for %s\n", dsn);
        csilk_db_pool_free(pool);
        return NULL;
    }
    pico_cli_store_import_legacy_locked(pool);
    pico_cli_store_history_import_locked(pool);
    pico_cli_store_catalog_import_locked(pool);
    pico_cli_store_memories_import_locked(pool);
    store_chmod_files(dsn);
    g_cli_pool = pool;
    return g_cli_pool;
}

int
pico_cli_store_init(void)
{
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    pico_cli_store_unlock();
    return pool ? 0 : -1;
}

bool
pico_cli_store_ready(void)
{
    pico_cli_store_lock();
    bool ok = pico_cli_store_open_locked() != NULL;
    pico_cli_store_unlock();
    return ok;
}

void
pico_cli_store_shutdown(void)
{
    pico_cli_store_lock();
    if (g_cli_pool) {
        (void)csilk_db_exec(g_cli_pool, "PRAGMA wal_checkpoint(TRUNCATE);");
        csilk_db_pool_free(g_cli_pool);
        g_cli_pool = NULL;
    }
    g_cli_open_attempted = false;
    pico_cli_store_unlock();
}

int
pico_cli_store_tx_begin(csilk_db_pool_t* pool)
{
    return (pool && csilk_db_exec(pool, "BEGIN IMMEDIATE;") == 0) ? 0 : -1;
}

int
pico_cli_store_tx_commit(csilk_db_pool_t* pool)
{
    if (!pool) {
        return -1;
    }
    if (csilk_db_exec(pool, "COMMIT;") == 0) {
        return 0;
    }
    (void)csilk_db_exec(pool, "ROLLBACK;");
    return -1;
}

void
pico_cli_store_tx_rollback(csilk_db_pool_t* pool)
{
    if (pool) {
        (void)csilk_db_exec(pool, "ROLLBACK;");
    }
}
