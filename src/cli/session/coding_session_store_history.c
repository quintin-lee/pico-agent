/**
 * @file coding_session_store_history.c
 * @brief Persistent CLI/TUI input history (Ctrl+R prompt recall) in SQLite.
 *
 * Replaces the legacy history.jsonl file as the authoritative store once the
 * pool is available: appends INSERT into cli_input_history (deduplicated
 * against the most recent entry), loads return the newest `max_items` entries
 * oldest-first. The legacy JSONL file is imported once (consecutive duplicate
 * lines collapsed, matching the old read-time dedup) and kept as a backup;
 * the cli_input_history_imports marker prevents re-import after delete or
 * partial failures.
 */

#include "cli/session/coding_session_store_internal.h"

#include "cli/session/coding_session_priv.h"
#include "common/db.h"
#include "common/db_params.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define CLI_HISTORY_IMPORT_MARKER "history.jsonl"

/* Parse legacy JSONL text lines: skip blanks, collapse consecutive duplicates
 * (the old file backend deduped at read time). Returns a malloc'd array the
 * caller frees element-wise with history_free_items(). */
static char**
history_parse_jsonl(const char* raw, size_t* out_count)
{
    *out_count = 0;
    if (!raw) {
        return NULL;
    }
    size_t cap = 16;
    char** items = (char**)calloc(cap, sizeof(char*));
    if (!items) {
        return NULL;
    }
    size_t       count = 0;
    const char*  cur = raw;
    while (*cur) {
        const char* nl = strchr(cur, '\n');
        size_t      seg_len = nl ? (size_t)(nl - cur) : strlen(cur);
        char*       seg = (char*)malloc(seg_len + 1);
        if (!seg) {
            break;
        }
        memcpy(seg, cur, seg_len);
        seg[seg_len] = '\0';
        size_t slen = seg_len;
        while (slen > 0 && seg[slen - 1] == '\r') {
            seg[--slen] = '\0';
        }
        if (seg[0]) {
            csilk_json_t* obj = csilk_json_parse(seg);
            free(seg);
            const char* txt = obj ? csilk_json_get_string(obj, "text") : NULL;
            if (txt && txt[0]) {
                bool dup = count > 0 && items[count - 1] && strcmp(items[count - 1], txt) == 0;
                if (!dup) {
                    if (count >= cap) {
                        size_t   ncap = cap * 2;
                        char**   nitems = (char**)realloc(items, ncap * sizeof(char*));
                        if (!nitems) {
                            break;
                        }
                        items = nitems;
                        cap = ncap;
                    }
                    items[count] = strdup(txt);
                    if (items[count]) {
                        count++;
                    }
                }
            }
            csilk_json_free(obj);
        } else {
            free(seg);
        }
        if (!nl) {
            break;
        }
        cur = nl + 1;
    }
    *out_count = count;
    return items;
}

static void
history_free_items(char** items, size_t count)
{
    if (!items) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free(items[i]);
    }
    free(items);
}

void
pico_cli_store_history_import_locked(csilk_db_pool_t* pool)
{
    if (!pool) {
        return;
    }
    char path[PATH_MAX];
    if (!pico_cli_history_file_path(path, sizeof(path))) {
        return;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return;
    }
    csilk_db_param_t marker_params[] = {
        db_param_text(CLI_HISTORY_IMPORT_MARKER), csilk_db_params_end(),
    };
    csilk_json_t* marker_rows = csilk_db_query_param_json_typed(
        pool, "SELECT 1 AS x FROM cli_input_history_imports WHERE marker = ?", marker_params);
    bool already = marker_rows && csilk_json_array_size(marker_rows) > 0;
    csilk_json_free(marker_rows);
    if (already) {
        return;
    }

    size_t raw_len = 0;
    char*  raw = pico_cs_read_file_limited(path, 8 * 1024 * 1024, &raw_len, NULL);
    if (!raw) {
        return;
    }
    size_t count = 0;
    char** items = history_parse_jsonl(raw, &count);
    free(raw);
    if (!items) {
        return;
    }

    int64_t imported_at = (int64_t)time(NULL);
    int64_t created_at = (int64_t)st.st_mtime;
    int     rc = 0;
    if (pico_cli_store_tx_begin(pool) != 0) {
        history_free_items(items, count);
        return;
    }
    for (size_t i = 0; i < count; i++) {
        csilk_db_param_t ins[] = {
            db_param_text(items[i]), db_param_i64(created_at), csilk_db_params_end(),
        };
        if (csilk_db_exec_param_typed(
                pool, "INSERT INTO cli_input_history (text, created_at) VALUES (?, ?)", ins) != 0) {
            rc = -1;
            break;
        }
    }
    csilk_db_param_t mark[] = {
        db_param_text(CLI_HISTORY_IMPORT_MARKER), db_param_i64(imported_at),
        csilk_db_params_end(),
    };
    if (rc == 0 &&
        csilk_db_exec_param_typed(
            pool,
            "INSERT OR IGNORE INTO cli_input_history_imports (marker, imported_at) "
            "VALUES (?, ?)",
            mark) != 0) {
        rc = -1;
    }
    if (rc != 0) {
        pico_cli_store_tx_rollback(pool);
    } else if (pico_cli_store_tx_commit(pool) != 0) {
        rc = -1;
    }
    history_free_items(items, count);
    if (rc == 0 && count > 0) {
        CSILK_LOG_I("cli session db: imported legacy input history (%zu entries)", count);
    }
}

int
pico_cli_store_history_append(const char* line)
{
    if (!line || !line[0]) {
        return 0;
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
    /* Dedup against the most recent entry (matches the legacy read-time
     * consecutive-duplicate collapse). */
    const csilk_db_param_t no_params[] = {csilk_db_params_end()};
    csilk_json_t*          last_rows = csilk_db_query_param_json_typed(
        pool, "SELECT text FROM cli_input_history ORDER BY seq DESC LIMIT 1", no_params);
    if (!last_rows) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    bool dup = false;
    if (csilk_json_array_size(last_rows) > 0) {
        const char* last_text = csilk_json_get_string(csilk_json_array_get(last_rows, 0), "text");
        dup = last_text && strcmp(last_text, line) == 0;
    }
    csilk_json_free(last_rows);
    if (dup) {
        rc = pico_cli_store_tx_commit(pool);
        goto done;
    }
    csilk_db_param_t ins[] = {
        db_param_text(line), db_param_i64((int64_t)time(NULL)), csilk_db_params_end(),
    };
    if (csilk_db_exec_param_typed(
            pool, "INSERT INTO cli_input_history (text, created_at) VALUES (?, ?)", ins) != 0) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    rc = pico_cli_store_tx_commit(pool);
done:
    pico_cli_store_unlock();
    return rc;
}

size_t
pico_cli_store_history_load(char** out_items, size_t max_items)
{
    if (!out_items || max_items == 0) {
        return 0;
    }
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return 0;
    }
    csilk_db_param_t params[] = {db_param_i64((int64_t)max_items), csilk_db_params_end()};
    csilk_json_t*    rows = csilk_db_query_param_json_typed(
        pool, "SELECT text FROM cli_input_history ORDER BY seq DESC LIMIT ?", params);
    if (!rows) {
        pico_cli_store_unlock();
        return 0;
    }
    size_t n = csilk_json_array_size(rows);
    if (n > max_items) {
        n = max_items;
    }
    /* Rows are newest-first; emit oldest-first to match the legacy contract. */
    for (size_t i = 0; i < n; i++) {
        const char* txt = csilk_json_get_string(csilk_json_array_get(rows, n - 1 - i), "text");
        out_items[i] = txt ? strdup(txt) : NULL;
        if (!out_items[i]) {
            n = i;
            break;
        }
    }
    csilk_json_free(rows);
    pico_cli_store_unlock();
    return n;
}
