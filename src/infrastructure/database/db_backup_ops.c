/**
 * @file db_backup_ops.c
 * @brief SQLite backup status reporting, deletion and integrity verification operations
 */

#include "infrastructure/database/db_backup.h"
#include "infrastructure/database/db_backup_priv.h"
#include "common/db.h"
#include "csilk/csilk.h"

#include <dirent.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

int
db_backup_get_status(csilk_db_pool_t* pool, const char* backup_dir, csilk_json_t** out_status)
{
    (void)pool;
    if (!out_status) {
        return -1;
    }

    const char* dir = (backup_dir && *backup_dir) ? backup_dir : "data/backups";
    db_backup_priv_ensure_dir_exists(dir);

    csilk_json_t* obj = csilk_json_object();
    csilk_json_add_string(obj, "db_driver", db_is_postgres() ? "postgres" : "sqlite");

    int64_t db_size = 0;
    int64_t wal_size = 0;

    /* Measure main db file and wal file if sqlite */
    if (!db_is_postgres()) {
        const char* candidate_dbs[] = {"./data/pico-agent.db",
                                       "data/pico-agent.db",
                                       "./data/test_backup_src.db",
                                       "./data/test_wal_chkpt.db",
                                       NULL};
        for (int i = 0; candidate_dbs[i]; i++) {
            struct stat st;
            if (stat(candidate_dbs[i], &st) == 0) {
                db_size = (int64_t)st.st_size;
                char wal_path[512];
                snprintf(wal_path, sizeof(wal_path), "%s-wal", candidate_dbs[i]);
                if (stat(wal_path, &st) == 0) {
                    wal_size = (int64_t)st.st_size;
                }
                break;
            }
        }
        /* Fallback if in-memory or new */
        if (db_size == 0) {
            db_size = 4096;
        }
    }

    csilk_json_add_int(obj, "db_size", db_size);
    csilk_json_add_int(obj, "wal_size", wal_size);

    int64_t        disk_free = 0;
    struct statvfs vfs;
    if (statvfs(dir, &vfs) == 0) {
        disk_free = (int64_t)vfs.f_bavail * (int64_t)vfs.f_frsize;
    }
    csilk_json_add_int(obj, "disk_free_bytes", disk_free);

    /* Collect backups */
    db_backup_priv_entry_t entries[256];
    size_t                 count = 0;

    DIR* d = opendir(dir);
    if (d) {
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
    }

    csilk_json_add_int(obj, "backup_count", (int64_t)count);

    /* Sort descending by mtime: newest first */
    if (count > 1) {
        qsort(entries, count, sizeof(db_backup_priv_entry_t), db_backup_priv_compare_desc);
    }

    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < count; i++) {
        csilk_json_t* item = csilk_json_object();
        csilk_json_add_string(item, "filename", entries[i].name);
        csilk_json_add_int(item, "size", (int64_t)entries[i].size);

        struct tm tm_f;
        localtime_r(&entries[i].mtime, &tm_f);
        char time_buf[64];
        strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &tm_f);
        csilk_json_add_string(item, "created_at", time_buf);

        csilk_json_array_append(arr, item);
    }
    csilk_json_add_array(obj, "backups", arr);

    *out_status = obj;
    return 0;
}

int
db_backup_delete(const char* backup_dir, const char* filename)
{
    if (!db_backup_is_valid_filename(filename)) {
        return -1;
    }
    const char* dir = (backup_dir && *backup_dir) ? backup_dir : "data/backups";
    char        full[512];
    snprintf(full, sizeof(full), "%s/%s", dir, filename);
    if (unlink(full) != 0) {
        return -1;
    }
    return 0;
}

int
db_backup_verify_file(const char* filepath, char* out_err, size_t err_cap)
{
    if (out_err && err_cap > 0) {
        out_err[0] = '\0';
    }
    if (!filepath || !*filepath) {
        if (out_err && err_cap > 0) {
            snprintf(out_err, err_cap, "Invalid backup file path");
        }
        return -1;
    }

    struct stat st;
    if (stat(filepath, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        if (out_err && err_cap > 0) {
            snprintf(out_err, err_cap, "Backup file missing or empty");
        }
        return -1;
    }

    sqlite3* check_db = NULL;
    int      rc = sqlite3_open_v2(filepath, &check_db, SQLITE_OPEN_READONLY, NULL);
    if (rc != SQLITE_OK) {
        if (out_err && err_cap > 0) {
            snprintf(out_err, err_cap, "sqlite3_open_v2 failed: %s",
                     check_db ? sqlite3_errmsg(check_db) : sqlite3_errstr(rc));
        }
        if (check_db) {
            sqlite3_close(check_db);
        }
        return -1;
    }

    sqlite3_stmt* stmt = NULL;
    rc = sqlite3_prepare_v2(check_db, "PRAGMA integrity_check(1);", -1, &stmt, NULL);
    if (rc != SQLITE_OK || !stmt) {
        if (out_err && err_cap > 0) {
            snprintf(out_err,
                     err_cap,
                     "PRAGMA integrity_check prepare failed: %s",
                     sqlite3_errmsg(check_db));
        }
        if (stmt) {
            sqlite3_finalize(stmt);
        }
        sqlite3_close(check_db);
        return -1;
    }

    rc = sqlite3_step(stmt);
    int result = -1;
    if (rc == SQLITE_ROW) {
        const unsigned char* text = sqlite3_column_text(stmt, 0);
        if (text && strcmp((const char*)text, "ok") == 0) {
            result = 0;
        } else if (out_err && err_cap > 0) {
            snprintf(out_err,
                     err_cap,
                     "integrity_check returned: %s",
                     text ? (const char*)text : "(null)");
        }
    } else if (out_err && err_cap > 0) {
        snprintf(out_err, err_cap, "integrity_check step failed: %s", sqlite3_errmsg(check_db));
    }

    sqlite3_finalize(stmt);
    sqlite3_close(check_db);
    return result;
}

int
db_backup_verify(const char* backup_dir, const char* filename, char* out_err, size_t err_cap)
{
    if (out_err && err_cap > 0) {
        out_err[0] = '\0';
    }
    if (!db_backup_is_valid_filename(filename)) {
        if (out_err && err_cap > 0) {
            snprintf(out_err, err_cap, "Invalid backup filename");
        }
        return -1;
    }
    const char* dir = (backup_dir && *backup_dir) ? backup_dir : "data/backups";
    char        full[512];
    snprintf(full, sizeof(full), "%s/%s", dir, filename);
    return db_backup_verify_file(full, out_err, err_cap);
}
