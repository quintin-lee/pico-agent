/**
 * @file db.c
 * @brief Database connection pool lifecycle, migration execution and driver adaptation implementation
 *
 * Implements SQLite / PostgreSQL connection pool creation, runtime WAL optimization,
 * multi-version hot database migrations (schema migration and data backfill), and global connection pool singleton maintenance.
 */
#include "common/db_params.h"

#include "db.h"
#include "config.h"
#include "csilk/csilk.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <pthread.h>
#if __has_include(<libpq-fe.h>)
#include <libpq-fe.h>
#endif

/**
 * @brief Internal static variable: global database connection pool singleton
 */
static csilk_db_pool_t* g_pool = NULL;

/**
 * @brief Internal static variable: whether the current running database is PostgreSQL (1: PG, 0: SQLite)
 */
static int g_is_postgres = 0;

/**
 * @brief Connection count for the PostgreSQL connection pool (csilk#6 multi-pool)
 *
 * csilk_db_pool_new() is equivalent to max_conns=1: all csilk_db_with_conn() /
 * acquire() callers get the same connection, serialized by a mutex across threads.
 * Request multiple pools explicitly for PostgreSQL so different threads can each hold a connection.
 *
 * Not enabled for SQLite: file-level write locks are already serialized, multiple connections only help for reads,
 * and with a ":memory:" DSN each connection is an independent database.
 *
 * Note: this pool addresses 'concurrency between csilk common APIs'; each HTTP request currently
 * runs its usecase serially on the same worker thread, so concurrency benefits only materialize when
 * request-level concurrency or tool-level parallelism (AI runtime pthread workers) actually hits the DB.
 */
#define MF_DB_DEFAULT_POOL_CONNS 8

/**
 * @brief Initialize the global database connection pool
 *
 * @param[out] out_pool address to receive the connection pool pointer
 * @return int 0 on success, -1 on failure
 */
void
db_redact_dsn(const char* dsn, char* out, size_t out_sz)
{
    if (!out || out_sz == 0) {
        return;
    }
    if (!dsn) {
        out[0] = '\0';
        return;
    }

    size_t wi = 0;
    size_t i = 0;
    size_t n = strlen(dsn);

    /* URL form (postgres://user:pass@host/db or postgresql://user:pass@host/db) */
    const char* scheme = strstr(dsn, "://");
    if (scheme) {
        size_t auth_start = (size_t)(scheme - dsn) + 3;
        size_t at_pos = auth_start;
        while (at_pos < n && dsn[at_pos] != '@' && dsn[at_pos] != '/' && dsn[at_pos] != '?' &&
               dsn[at_pos] != '#') {
            at_pos++;
        }
        if (at_pos < n && dsn[at_pos] == '@') {
            /* Take the first ':' as the user:pass separator */
            size_t colon = auth_start;
            while (colon < at_pos && dsn[colon] != ':') {
                colon++;
            }
            if (colon < at_pos) {
                size_t prefix_len = colon + 1;
                size_t copy_len = prefix_len < (out_sz - 1) ? prefix_len : (out_sz - 1);
                memcpy(out + wi, dsn, copy_len);
                wi += copy_len;
                const char* mask = "***";
                for (size_t k = 0; mask[k] && wi + 1 < out_sz; k++) {
                    out[wi++] = mask[k];
                }
                i = at_pos;
            }
        }
    }

    /* Scan character by character for password=... in libpq key=value or URL query */
    while (i < n && wi + 1 < out_sz) {
        bool at_boundary = (i == 0 || isspace((unsigned char)dsn[i - 1]) || dsn[i - 1] == '?' ||
                            dsn[i - 1] == '&');
        if (at_boundary && (n - i) >= 8 && strncasecmp(dsn + i, "password", 8) == 0) {
            size_t j = i + 8;
            while (j < n && (dsn[j] == ' ' || dsn[j] == '\t')) {
                j++;
            }
            if (j < n && dsn[j] == '=') {
                j++;
                while (j < n && (dsn[j] == ' ' || dsn[j] == '\t')) {
                    j++;
                }
                const char* rep = "password=***";
                for (size_t k = 0; rep[k] && wi + 1 < out_sz; k++) {
                    out[wi++] = rep[k];
                }
                if (j < n && dsn[j] == '\'') {
                    j++;
                    while (j < n) {
                        if (dsn[j] == '\\' && j + 1 < n) {
                            j += 2;
                            continue;
                        }
                        if (dsn[j] == '\'') {
                            j++;
                            break;
                        }
                        j++;
                    }
                } else {
                    while (j < n && !isspace((unsigned char)dsn[j]) && dsn[j] != '&') {
                        j++;
                    }
                }
                i = j;
                continue;
            }
        }
        out[wi++] = dsn[i++];
    }
    out[wi] = '\0';
}

int
db_init(csilk_db_pool_t** out_pool)
{
    csilk_db_init();

    /*
     * Database configuration is supplied entirely by environment variables (PICO_AGENT_DB_DRIVER / PICO_AGENT_DB_DSN).
     * Historically driver/dsn written to config/db.json by setup were also read, but that caused
     * precedence conflicts between env and stale files in container deployments (initialized PG deployments
     * were misdetected as uninitialized). The db.json read path is now removed; env is the sole authoritative source
     * and db.json is no longer read or written.
     */
    char        drv_buf[64] = {0};
    char        dsn_buf[512] = {0};
    /* PICO_AGENT_CLI_SESSIONS_DSN is reserved for the CLI/TUI session store, which
     * keeps its sessions in a dedicated database (default ~/.pico-agent/sessions.db)
     * and must never mix with the main web/serve database. */
    const char* driver_env =
        config_secret_get("DB_DRIVER", drv_buf, sizeof(drv_buf));
    const char* dsn_env =
        config_secret_get("DB_DSN", dsn_buf, sizeof(dsn_buf));
    if (!driver_env) {
        driver_env =
            config_secret_get("CLI_SESSIONS_DB_DRIVER", drv_buf, sizeof(drv_buf));
    }
    if (!dsn_env) {
        dsn_env =
            config_secret_get("CLI_SESSIONS_DSN", dsn_buf, sizeof(dsn_buf));
    }

    const char* driver = driver_env ? driver_env : "sqlite";
    const char* dsn = dsn_env ? dsn_env
                              : (strcmp(driver, "postgres") == 0
                                     ? "host=localhost user=pico_agent dbname=pico_agent"
                                     : "./data/pico-agent.db");

    g_is_postgres = (strcmp(driver, "postgres") == 0);
    char safe_dsn[512];
    db_redact_dsn(dsn, safe_dsn, sizeof(safe_dsn));
    CSILK_LOG_I("DB driver=%s dsn=%s (env-only, config/db.json not consulted)", driver, safe_dsn);

    if (!g_is_postgres) {
        /* Auto-create the data directory if the DSN is a file path */
        char dir[512];
        strncpy(dir, dsn, sizeof(dir) - 1);
        dir[sizeof(dir) - 1] = '\0';
        char* slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            mkdir(dir, 0755);
        }
    }
    /* csilk#6: csilk_db_pool_new() is hard-wired to max_conns=1, which
     * serialises every caller (including the parallel tool workers) onto a
     * single connection.  Request an explicit pool for PostgreSQL, where
     * multiple real connections are usable; keep SQLite at 1 because a
     * file-level write lock serialises writes anyway and ":memory:" would
     * give each connection its own private database. */
    int pool_conns = 1;
    if (g_is_postgres) {
        pool_conns = MF_DB_DEFAULT_POOL_CONNS;
    }
    g_pool = csilk_db_pool_new_ex(driver, dsn, pool_conns);
    if (!g_pool) {
        CSILK_LOG_E("Failed to create database pool driver=%s dsn=%s conns=%d",
                    driver,
                    safe_dsn,
                    pool_conns);
        return -1;
    }
    CSILK_LOG_I("Database pool ready: driver=%s conns=%d", driver, pool_conns);

    if (!g_is_postgres) {
        /* csilk#4: apply dialect optimisations through the driver-aware
         * entry point instead of hand-written PRAGMA strings.  This keeps
         * the dialect knowledge inside the driver (a PG pool treats these
         * kinds as no-ops instead of executing SQLite PRAGMA syntax). */
        (void)csilk_db_set_pragma(g_pool, CSILK_DB_PRAGMA_JOURNAL_MODE, "WAL");
        (void)csilk_db_set_pragma(g_pool, CSILK_DB_PRAGMA_BUSY_TIMEOUT, "5000");
        (void)csilk_db_set_pragma(g_pool, CSILK_DB_PRAGMA_SYNCHRONOUS, "NORMAL");
        (void)csilk_db_set_pragma(g_pool, CSILK_DB_PRAGMA_FOREIGN_KEYS, "ON");
        csilk_db_exec(g_pool, "UPDATE ai_traces SET top_p = 0.0 WHERE typeof(top_p) = 'text';");
        csilk_db_exec(g_pool,
                      "UPDATE ai_traces SET temperature = 0.0 WHERE typeof(temperature) = 'text';");

        /* Observability: log the actual linked SQLite library version; RETURNING syntax requires 3.35+ */
        CSILK_LOG_I("SQLite version: %s (min required 3.35 for RETURNING; "
                    "older versions will fail on repository files using RETURNING)",
                    sqlite3_libversion());
    }

    *out_pool = g_pool;
    return 0;
}

/**
 * @brief Get the global connection pool instance pointer
 *
 * @return csilk_db_pool_t* connection pool pointer
 */
csilk_db_pool_t*
db_get_pool(void)
{
    return g_pool;
}

/**
 * @brief Return whether the current database is in PostgreSQL mode
 *
 * @return int 1 for PG, 0 for SQLite
 */
int
db_is_postgres(void)
{
    return g_is_postgres;
}

int
db_wal_checkpoint(csilk_db_pool_t* pool)
{
    if (!pool) {
        return -1;
    }
    if (g_is_postgres) {
        return 0;
    }
    int rc = csilk_db_exec(pool, "PRAGMA wal_checkpoint(TRUNCATE);");
    if (rc != 0) {
        CSILK_LOG_W("db_wal_checkpoint failed, rc=%d", rc);
        return -1;
    }
    CSILK_LOG_I("db_wal_checkpoint(TRUNCATE) succeeded");
    return 0;
}

static pthread_mutex_t  g_tx_mutex;
static pthread_once_t   g_tx_mutex_once = PTHREAD_ONCE_INIT;
static void*            g_tx_pinned_conn = NULL;
static csilk_db_pool_t* g_tx_pinned_pool = NULL;
static int              g_tx_pin_depth = 0;

/* PostgreSQL supports independent multi-connection concurrency via its pool:
 * keep transaction pinning per-thread instead of serializing all writers on g_tx_mutex. */
static _Thread_local void*            tls_pg_pinned_conn = NULL;
static _Thread_local csilk_db_pool_t* tls_pg_pinned_pool = NULL;
static _Thread_local int              tls_pg_pin_depth = 0;

static void
init_tx_mutex(void)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_tx_mutex, &attr);
    pthread_mutexattr_destroy(&attr);
}

typedef struct {
    csilk_db_pool_t* pool;
    const char*      name;
    db_tx_scope_t*   scope;
    int              in_tx;
} tx_with_conn_ctx_t;

static int
in_tx_with_conn_cb(void* conn, void* user_ctx)
{
    (void)conn;
    tx_with_conn_ctx_t* tc = (tx_with_conn_ctx_t*)user_ctx;
    tc->in_tx = csilk_db_in_transaction(tc->pool);
    return 0;
}

static int
tx_begin_with_conn_cb(void* conn, void* user_ctx)
{
    (void)conn;
    tx_with_conn_ctx_t* tc = (tx_with_conn_ctx_t*)user_ctx;
    return csilk_db_tx_scope_begin(tc->pool, tc->name, tc->scope);
}

static void
tx_release_pinned_conn_locked(void)
{
    if (g_tx_pin_depth > 0) {
        g_tx_pin_depth--;
    }
    if (g_tx_pin_depth == 0 && g_tx_pinned_pool && g_tx_pinned_conn) {
        csilk_db_pool_put(g_tx_pinned_pool, g_tx_pinned_conn);
        g_tx_pinned_conn = NULL;
        g_tx_pinned_pool = NULL;
    }
}

static void
pg_release_pinned_conn(void)
{
    if (tls_pg_pin_depth > 0) {
        tls_pg_pin_depth--;
    }
    if (tls_pg_pin_depth == 0 && tls_pg_pinned_pool && tls_pg_pinned_conn) {
        csilk_db_pool_put(tls_pg_pinned_pool, tls_pg_pinned_conn);
        tls_pg_pinned_conn = NULL;
        tls_pg_pinned_pool = NULL;
    }
}

int
db_in_transaction(csilk_db_pool_t* pool)
{
    if (!pool) {
        return 0;
    }
    tx_with_conn_ctx_t tc = {.pool = pool, .in_tx = 0};
    if (csilk_db_with_conn(pool, in_tx_with_conn_cb, &tc) != 0) {
        return 0;
    }
    return tc.in_tx;
}

int
db_tx_scope_begin(csilk_db_pool_t* pool, const char* name, db_tx_scope_t* scope)
{
    if (!pool || !scope) {
        return -1;
    }

    if (g_is_postgres) {
        if (tls_pg_pin_depth == 0) {
            void* conn = NULL;
            if (csilk_db_pool_acquire_timeout(pool, &conn, 5000) != 0 || !conn) {
                return -1;
            }
            tls_pg_pinned_pool = pool;
            tls_pg_pinned_conn = conn;
            tls_pg_pin_depth = 1;
        } else if (tls_pg_pinned_pool != pool) {
            return -1;
        } else {
            tls_pg_pin_depth++;
        }

        tx_with_conn_ctx_t tc = {.pool = pool, .name = name, .scope = scope};
        int                rc = csilk_db_with_conn(pool, tx_begin_with_conn_cb, &tc);
        if (rc != 0) {
            pg_release_pinned_conn();
        }
        return rc;
    }

    pthread_once(&g_tx_mutex_once, init_tx_mutex);
    if (pthread_mutex_lock(&g_tx_mutex) != 0) {
        return -1;
    }

    if (g_tx_pin_depth == 0) {
        void* conn = NULL;
        if (csilk_db_pool_acquire_timeout(pool, &conn, 5000) != 0 || !conn) {
            pthread_mutex_unlock(&g_tx_mutex);
            return -1;
        }
        g_tx_pinned_pool = pool;
        g_tx_pinned_conn = conn;
        g_tx_pin_depth = 1;
    } else if (g_tx_pinned_pool != pool) {
        pthread_mutex_unlock(&g_tx_mutex);
        return -1;
    } else {
        g_tx_pin_depth++;
    }

    tx_with_conn_ctx_t tc = {.pool = pool, .name = name, .scope = scope};
    int                rc = csilk_db_with_conn(pool, tx_begin_with_conn_cb, &tc);
    if (rc != 0) {
        tx_release_pinned_conn_locked();
        pthread_mutex_unlock(&g_tx_mutex);
    }
    return rc;
}

int
db_tx_scope_commit(csilk_db_pool_t* pool, db_tx_scope_t* scope)
{
    bool was_active = (pool != NULL && scope != NULL && scope->active);
    bool is_sp = was_active ? scope->is_savepoint : false;
    if (was_active && !is_sp && g_is_postgres) {
        csilk_json_t* probe = csilk_db_query_json(pool, "SELECT 1");
        if (!probe) {
            CSILK_LOG_E("db_tx_scope_commit: PostgreSQL transaction is aborted (25P02); "
                        "forcing rollback");
            (void)csilk_db_tx_scope_rollback(pool, scope);
            pg_release_pinned_conn();
            return -1;
        }
        csilk_json_free(probe);
    }

    char sp_name[64] = {0};
    if (was_active && is_sp) {
        snprintf(sp_name, sizeof(sp_name), "%s", scope->name);
    }

    int rc = csilk_db_tx_scope_commit(pool, scope);
    if (was_active) {
        if (rc != 0) {
            /* COMMIT / RELEASE SAVEPOINT failed and scope->active is now false:
             * ensure the pinned connection is rolled back before release. */
            if (is_sp && sp_name[0]) {
                char rb_sql[128];
                snprintf(rb_sql, sizeof(rb_sql), "ROLLBACK TO SAVEPOINT %s;", sp_name);
                (void)csilk_db_exec(pool, rb_sql);
                snprintf(rb_sql, sizeof(rb_sql), "RELEASE SAVEPOINT %s;", sp_name);
                (void)csilk_db_exec(pool, rb_sql);
            } else {
                (void)csilk_db_exec(pool, "ROLLBACK;");
            }
        }
        if (g_is_postgres) {
            pg_release_pinned_conn();
        } else {
            tx_release_pinned_conn_locked();
            pthread_mutex_unlock(&g_tx_mutex);
        }
    }
    return rc;
}

int
db_tx_scope_rollback(csilk_db_pool_t* pool, db_tx_scope_t* scope)
{
    bool was_active = (pool != NULL && scope != NULL && scope->active);
    int  rc = csilk_db_tx_scope_rollback(pool, scope);
    if (was_active) {
        if (g_is_postgres) {
            pg_release_pinned_conn();
        } else {
            tx_release_pinned_conn_locked();
            pthread_mutex_unlock(&g_tx_mutex);
        }
    }
    return rc;
}
