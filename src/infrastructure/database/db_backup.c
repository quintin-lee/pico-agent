/**
 * @file db_backup.c
 * @brief SQLite official online hot backup engine, atomic write and history rotation implementation
 */

#include "infrastructure/database/db_backup.h"
#include "infrastructure/database/db_backup_priv.h"
#include "common/db.h"
#include "csilk/csilk.h"
#include "csilk/drivers/db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sqlite3.h>
#include <errno.h>

bool
db_backup_is_valid_filename(const char* filename)
{
    if (!filename || !*filename) {
        return false;
    }
    size_t len = strlen(filename);
    if (len < 5 || len > 128) {
        return false;
    }
    /* Must end with .db */
    if (strcmp(filename + len - 3, ".db") != 0) {
        return false;
    }
    /* Strictly allow alphanumeric, underscore, hyphen, and period. No slashes, no .. */
    if (strstr(filename, "..") != NULL) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        char c = filename[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.')) {
            return false;
        }
    }
    return true;
}

int
db_backup_priv_ensure_dir_exists(const char* path)
{
    if (!path || !*path) {
        return -1;
    }
    struct stat st;
    if (stat(path, &st) == 0) {
        if (S_ISDIR(st.st_mode)) {
            return 0;
        }
        return -1;
    }

    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (tmp[len - 1] == '/') {
        tmp[len - 1] = '\0';
    }

    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static int
compare_backup_asc(const void* a, const void* b)
{
    const db_backup_priv_entry_t* ea = (const db_backup_priv_entry_t*)a;
    const db_backup_priv_entry_t* eb = (const db_backup_priv_entry_t*)b;
    if (ea->mtime < eb->mtime) {
        return -1;
    }
    if (ea->mtime > eb->mtime) {
        return 1;
    }
    return strcmp(ea->name, eb->name);
}

int
db_backup_priv_compare_desc(const void* a, const void* b)
{
    return compare_backup_asc(b, a);
}

typedef struct {
    sqlite3* db;
    int      last_sqlite_rc;
} mf_csilk_sqlite_conn_t;

typedef struct {
    char db_path[512];
    bool ok;
} backup_path_ctx_t;

static int
backup_read_db_path_cb(void* raw_conn, void* user_ctx)
{
    mf_csilk_sqlite_conn_t* conn = (mf_csilk_sqlite_conn_t*)raw_conn;
    backup_path_ctx_t*      ctx = (backup_path_ctx_t*)user_ctx;
    if (!conn || !conn->db || !ctx) {
        return -1;
    }
    const char* fn = sqlite3_db_filename(conn->db, "main");
    if (fn && fn[0]) {
        snprintf(ctx->db_path, sizeof(ctx->db_path), "%s", fn);
    } else {
        ctx->db_path[0] = '\0';
    }
    ctx->ok = true;
    return 0;
}

typedef struct {
    sqlite3* dest_db;
    int      rc;
} backup_inmem_ctx_t;

static int
backup_inmem_cb(void* raw_conn, void* user_ctx)
{
    mf_csilk_sqlite_conn_t* conn = (mf_csilk_sqlite_conn_t*)raw_conn;
    backup_inmem_ctx_t*     ctx = (backup_inmem_ctx_t*)user_ctx;
    if (!conn || !conn->db || !ctx || !ctx->dest_db) {
        return -1;
    }
    sqlite3_backup* backup = sqlite3_backup_init(ctx->dest_db, "main", conn->db, "main");
    if (!backup) {
        CSILK_LOG_E("sqlite3_backup_init failed: %s", sqlite3_errmsg(ctx->dest_db));
        ctx->rc = SQLITE_ERROR;
        return -1;
    }
    int rc;
    do {
        rc = sqlite3_backup_step(backup, 100);
        if (rc == SQLITE_OK || rc == SQLITE_BUSY || rc == SQLITE_LOCKED) {
            if (rc != SQLITE_OK) {
                sqlite3_sleep(25);
            } else {
                usleep(1000);
            }
        }
    } while (rc == SQLITE_OK || rc == SQLITE_BUSY || rc == SQLITE_LOCKED);
    sqlite3_backup_finish(backup);
    ctx->rc = rc;
    return (rc == SQLITE_DONE) ? 0 : -1;
}

int
db_backup_create(csilk_db_pool_t* pool,
                 const char*      backup_dir,
                 char*            out_filename,
                 size_t           out_filename_size)
{
    if (!pool || !out_filename || out_filename_size < 32) {
        return -1;
    }
    if (db_is_postgres()) {
        CSILK_LOG_W("Hot online backup is only supported in SQLite mode");
        return -1;
    }

    const char* dir = (backup_dir && *backup_dir) ? backup_dir : "data/backups";
    if (db_backup_priv_ensure_dir_exists(dir) != 0) {
        CSILK_LOG_E("Failed to create or access backup directory: %s", dir);
        return -1;
    }

    backup_path_ctx_t path_ctx = {.ok = false};
    if (csilk_db_with_conn(pool, backup_read_db_path_cb, &path_ctx) != 0 || !path_ctx.ok) {
        CSILK_LOG_E("Failed to obtain sqlite3 handle from pool");
        return -1;
    }

    sqlite3* ro_src_db = NULL;
    if (path_ctx.db_path[0]) {
        if (sqlite3_open_v2(
                path_ctx.db_path, &ro_src_db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL) !=
            SQLITE_OK) {
            if (ro_src_db) {
                sqlite3_close(ro_src_db);
                ro_src_db = NULL;
            }
            CSILK_LOG_E("Failed to open read-only sqlite snapshot handle for %s", path_ctx.db_path);
            return -1;
        }
        sqlite3_busy_timeout(ro_src_db, 5000);
    }

    time_t    now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    char fn[128];
    snprintf(fn,
             sizeof(fn),
             "pico_agent_backup_%04d%02d%02d_%02d%02d%02d.db",
             tm_now.tm_year + 1900,
             tm_now.tm_mon + 1,
             tm_now.tm_mday,
             tm_now.tm_hour,
             tm_now.tm_min,
             tm_now.tm_sec);

    char tmp_path[512];
    char final_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s/%s.tmp", dir, fn);
    snprintf(final_path, sizeof(final_path), "%s/%s", dir, fn);

    unlink(tmp_path);

    sqlite3* dest_db = NULL;
    int rc = sqlite3_open_v2(tmp_path, &dest_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
    if (rc != SQLITE_OK) {
        CSILK_LOG_E("Failed to open destination backup file: %s (rc=%d)", tmp_path, rc);
        if (dest_db) {
            sqlite3_close(dest_db);
        }
        if (ro_src_db) {
            sqlite3_close(ro_src_db);
        }
        return -1;
    }

    if (ro_src_db) {
        sqlite3_backup* backup = sqlite3_backup_init(dest_db, "main", ro_src_db, "main");
        if (!backup) {
            CSILK_LOG_E("sqlite3_backup_init failed: %s", sqlite3_errmsg(dest_db));
            sqlite3_close(dest_db);
            sqlite3_close(ro_src_db);
            unlink(tmp_path);
            return -1;
        }

        /* Step-by-step page copy (100 pages per step with 1ms yield to let writers proceed) */
        do {
            rc = sqlite3_backup_step(backup, 100);
            if (rc == SQLITE_OK || rc == SQLITE_BUSY || rc == SQLITE_LOCKED) {
                if (rc != SQLITE_OK) {
                    sqlite3_sleep(25);
                } else {
                    usleep(1000);
                }
            }
        } while (rc == SQLITE_OK || rc == SQLITE_BUSY || rc == SQLITE_LOCKED);

        sqlite3_backup_finish(backup);
        sqlite3_close(ro_src_db);
        ro_src_db = NULL;
    } else {
        /* :memory: database: execute backup safely under pool holder tracking */
        backup_inmem_ctx_t mem_ctx = {.dest_db = dest_db, .rc = SQLITE_ERROR};
        (void)csilk_db_with_conn(pool, backup_inmem_cb, &mem_ctx);
        rc = mem_ctx.rc;
    }

    sqlite3_close(dest_db);

    if (rc != SQLITE_DONE) {
        CSILK_LOG_E("sqlite3_backup failed during copy (rc=%d)", rc);
        unlink(tmp_path);
        return -1;
    }

    char verify_err[256] = {0};
    if (db_backup_verify_file(tmp_path, verify_err, sizeof(verify_err)) != 0) {
        CSILK_LOG_E("SQLite backup integrity verification failed for %s: %s", tmp_path, verify_err);
        unlink(tmp_path);
        return -1;
    }

    /* Atomic rename to ensure valid complete backup file on disk */
    if (rename(tmp_path, final_path) != 0) {
        CSILK_LOG_E("Failed to rename temporary backup file to final path: %s", final_path);
        unlink(tmp_path);
        return -1;
    }

    snprintf(out_filename, out_filename_size, "%s", fn);
    CSILK_LOG_I("Hot database backup completed successfully: %s", final_path);

    /* Auto-rotate to keep last 7 copies */
    db_backup_rotate(dir, 7);
    return 0;
}

int
db_backup_rotate(const char* backup_dir, int max_keep)
{
    if (max_keep <= 0) {
        max_keep = 7;
    }
    const char* dir = (backup_dir && *backup_dir) ? backup_dir : "data/backups";
    DIR*        d = opendir(dir);
    if (!d) {
        return 0;
    }

    db_backup_priv_entry_t entries[256];
    size_t                 count = 0;

    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        if (!db_backup_is_valid_filename(de->d_name)) {
            continue;
        }
        char full[512];
        snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
            if (count < 256) {
                snprintf(entries[count].name, sizeof(entries[count].name), "%s", de->d_name);
                entries[count].mtime = st.st_mtime;
                entries[count].size = (size_t)st.st_size;
                count++;
            }
        }
    }
    closedir(d);

    if (count <= (size_t)max_keep) {
        return 0;
    }

    /* Sort ascending by mtime: oldest first */
    qsort(entries, count, sizeof(db_backup_priv_entry_t), compare_backup_asc);

    size_t to_delete = count - (size_t)max_keep;
    for (size_t i = 0; i < to_delete; i++) {
        char full[1024];
        int  n = snprintf(full, sizeof(full), "%s/%s", dir, entries[i].name);
        if (n < 0 || (size_t)n >= sizeof(full)) {
            CSILK_LOG_W("Skipping backup rotation due to path truncation: %s/%s",
                        dir,
                        entries[i].name);
            continue;
        }
        CSILK_LOG_I("Rotating out old backup: %s", full);
        unlink(full);
    }
    return 0;
}
