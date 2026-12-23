#include "application/ai/memory_usecases.h"
#include "common/db.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/memory_sync.h"
#include "services/ai/memory/user_memory.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define COLD_FACT_DAYS_THRESHOLD 120
#define BATCH_MAX_IDS 100
#define IMPORT_MAX_ITEMS 100

static void
set_err(int* out_code, char* out_msg, size_t msg_sz, int code, const char* msg)
{
    if (out_code) {
        *out_code = code;
    }
    if (out_msg && msg_sz > 0) {
        snprintf(out_msg, msg_sz, "%s", msg ? msg : "error");
    }
}

static void
local_today_s(char out[static 32])
{
    time_t    now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    snprintf(out, 32, "%04d-%02d-%02d", tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday);
}

static int
parse_ymd_days_old(const char* ts_str)
{
    if (!ts_str || strlen(ts_str) < 10) {
        return -1;
    }
    int y = 0, m = 0, d = 0;
    if (sscanf(ts_str, "%4d-%2d-%2d", &y, &m, &d) != 3 || y < 1970 || m < 1 || m > 12 || d < 1 ||
        d > 31) {
        return -1;
    }
    struct tm tmv = {0};
    tmv.tm_year = y - 1900;
    tmv.tm_mon = m - 1;
    tmv.tm_mday = d;
    tmv.tm_isdst = -1;
    time_t ts = mktime(&tmv);
    if (ts == (time_t)-1) {
        return -1;
    }
    double diff = difftime(time(NULL), ts);
    return diff > 0 ? (int)(diff / 86400.0) : 0;
}

static int
transition_status(csilk_db_pool_t*          pool,
                  int64_t        user_id,
                  int64_t        id,
                  const char*    required_from,
                  bool           clear_past_expiry,
                  csilk_json_t** out_data,
                  int*           out_code,
                  char*          out_msg,
                  size_t         msg_sz)
{
    if (!pool || user_id <= 0 || id <= 0 || !out_data) {
        set_err(out_code, out_msg, msg_sz, 1002, "Invalid parameter");
        return -1;
    }
    ai_memory_sync_flush_completions(pool);
    ai_memory_distill_flush_pending(pool);

    csilk_json_t* cur = mf_ai_memory_repo_get(pool, user_id, id);
    if (!cur) {
        set_err(out_code, out_msg, msg_sz, 1003, "Memory entry not found or access denied");
        return -1;
    }

    const char* cur_status = csilk_json_get_string(cur, "status");
    const char* cur_exp = csilk_json_get_string(cur, "expires_at");
    if (required_from && cur_status && strcmp(cur_status, required_from) != 0) {
        if (strcmp(cur_status, "active") == 0) {
            *out_data = cur;
            set_err(out_code, out_msg, msg_sz, 0, "ok");
            return 0;
        }
        csilk_json_free(cur);
        set_err(out_code, out_msg, msg_sz, 1004, "Current state does not allow this operation");
        return -1;
    }

    bool clear_exp = false;
    if (clear_past_expiry && cur_exp && cur_exp[0]) {
        char today[32];
        local_today_s(today);
        if (strncmp(cur_exp, today, 10) < 0) {
            clear_exp = true;
        }
    }
    csilk_json_free(cur);

    csilk_db_pool_t* db = pool;
    db_tx_scope_t    scope;
    if (db_tx_scope_begin(db, "memory_transition", &scope) != 0) {
        set_err(out_code, out_msg, msg_sz, 500, "Failed to start transaction");
        return -1;
    }
    if (mf_ai_memory_repo_update_ex(
            pool, user_id, id, NULL, NULL, NULL, -1, 1, -1, "active", NULL, clear_exp) != 0) {
        db_tx_scope_rollback(db, &scope);
        set_err(out_code, out_msg, msg_sz, 500, "Failed to update memory state");
        return -1;
    }
    (void)mf_ai_memory_repo_update_link_stale(pool, user_id, id, false, NULL, 0, true, "");
    (void)mf_ai_memory_repo_clear_archive_meta(pool, user_id, id);
    csilk_json_t* updated = mf_ai_memory_repo_get(pool, user_id, id);
    if (updated) {
        mf_memory_usecase_enqueue_sync_in_tx(pool, user_id, updated);
    }
    if (db_tx_scope_commit(db, &scope) != 0) {
        db_tx_scope_rollback(db, &scope);
        if (updated) {
            csilk_json_free(updated);
        }
        set_err(out_code, out_msg, msg_sz, 500, "Failed to commit state change");
        return -1;
    }
    ai_memory_sync_kick(pool);
    *out_data = updated ? updated : csilk_json_object();
    set_err(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

int
mf_memory_usecase_approve(csilk_db_pool_t*          pool,
                          int64_t        user_id,
                          int64_t        id,
                          csilk_json_t** out_data,
                          int*           out_code,
                          char*          out_msg,
                          size_t         msg_sz)
{
    return transition_status(
        pool, user_id, id, "candidate", false, out_data, out_code, out_msg, msg_sz);
}

int
mf_memory_usecase_restore(csilk_db_pool_t*          pool,
                          int64_t        user_id,
                          int64_t        id,
                          csilk_json_t** out_data,
                          int*           out_code,
                          char*          out_msg,
                          size_t         msg_sz)
{
    return transition_status(
        pool, user_id, id, "archived", true, out_data, out_code, out_msg, msg_sz);
}

static int
apply_single_batch_op(csilk_db_pool_t* pool, int64_t user_id, int64_t id, const char* action)
{
    csilk_json_t* res = NULL;
    int           code = 0;
    char          msg[128] = {0};
    int           rc = -1;

    if (strcmp(action, "approve") == 0) {
        rc = mf_memory_usecase_approve(pool, user_id, id, &res, &code, msg, sizeof(msg));
    } else if (strcmp(action, "restore") == 0) {
        rc = mf_memory_usecase_restore(pool, user_id, id, &res, &code, msg, sizeof(msg));
    } else if (strcmp(action, "delete") == 0) {
        rc = mf_memory_usecase_delete(pool, user_id, id, &code, msg, sizeof(msg));
    } else {
        mf_memory_update_cmd_t cmd = {0};
        cmd.user_id = user_id;
        cmd.id = id;
        cmd.pinned = -1;
        cmd.enabled = -1;
        cmd.locked = -1;
        if (strcmp(action, "archive") == 0) {
            cmd.status = "archived";
        } else if (strcmp(action, "enable") == 0) {
            cmd.enabled = 1;
        } else if (strcmp(action, "disable") == 0) {
            cmd.enabled = 0;
        } else if (strcmp(action, "lock") == 0) {
            cmd.locked = 1;
        } else if (strcmp(action, "unlock") == 0) {
            cmd.locked = 0;
        } else {
            return -1;
        }
        rc = mf_memory_usecase_update(pool, &cmd, &res, &code, msg, sizeof(msg));
    }
    if (res) {
        csilk_json_free(res);
    }
    return rc;
}

int
mf_memory_usecase_batch(csilk_db_pool_t*               pool,
                        int64_t             user_id,
                        const csilk_json_t* ids_arr,
                        const char*         action,
                        csilk_json_t**      out_data,
                        int*                out_code,
                        char*               out_msg,
                        size_t              msg_sz)
{
    if (!pool || user_id <= 0 || !ids_arr || !csilk_json_is_array(ids_arr) || !action ||
        !action[0] || !out_data) {
        set_err(out_code, out_msg, msg_sz, 1002, "Invalid parameter");
        return -1;
    }
    if (strcmp(action, "approve") != 0 && strcmp(action, "restore") != 0 &&
        strcmp(action, "archive") != 0 && strcmp(action, "delete") != 0 &&
        strcmp(action, "enable") != 0 && strcmp(action, "disable") != 0 &&
        strcmp(action, "lock") != 0 && strcmp(action, "unlock") != 0) {
        set_err(out_code, out_msg, msg_sz, 1002, "Unsupported batch operation");
        return -1;
    }
    size_t n = csilk_json_array_size(ids_arr);
    if (n == 0 || n > BATCH_MAX_IDS) {
        set_err(out_code, out_msg, msg_sz, 1002, "ids count must be between 1 and 100");
        return -1;
    }

    int           succeeded = 0;
    int           failed = 0;
    csilk_json_t* failed_ids = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* item = csilk_json_array_get(ids_arr, i);
        int64_t             id = 0;
        if (item && csilk_json_is_number(item)) {
            id = (int64_t)csilk_json_number_value(item);
        } else if (item && csilk_json_is_string(item)) {
            const char* s = csilk_json_string_value(item);
            if (s && s[0]) {
                id = strtoll(s, NULL, 10);
            }
        }
        if (id <= 0 || apply_single_batch_op(pool, user_id, id, action) != 0) {
            failed++;
            csilk_json_array_append(failed_ids, csilk_json_number((double)id));
        } else {
            succeeded++;
        }
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "action", action);
    csilk_json_add_int(resp, "succeeded", succeeded);
    csilk_json_add_int(resp, "failed", failed);
    csilk_json_add_array(resp, "failed_ids", failed_ids);
    *out_data = resp;
    set_err(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} md_buf_t;

static int
md_append(md_buf_t* b, const char* s)
{
    if (!b || !s) {
        return 0;
    }
    size_t slen = strlen(s);
    if (b->len + slen + 1 > b->cap) {
        size_t next = b->cap ? b->cap * 2 : 4096;
        while (next < b->len + slen + 1) {
            next *= 2;
        }
        char* p = realloc(b->data, next);
        if (!p) {
            return -1;
        }
        b->data = p;
        b->cap = next;
    }
    memcpy(b->data + b->len, s, slen);
    b->len += slen;
    b->data[b->len] = '\0';
    return 0;
}

int
mf_memory_usecase_export(csilk_db_pool_t*          pool,
                         int64_t        user_id,
                         const char*    format,
                         csilk_json_t** out_json,
                         char**         out_markdown,
                         int*           out_code,
                         char*          out_msg,
                         size_t         msg_sz)
{
    if (out_json) {
        *out_json = NULL;
    }
    if (out_markdown) {
        *out_markdown = NULL;
    }
    if (!pool || user_id <= 0) {
        set_err(out_code, out_msg, msg_sz, 1002, "Invalid parameter");
        return -1;
    }
    const char* fmt = (format && format[0]) ? format : "json";
    if (strcmp(fmt, "json") != 0 && strcmp(fmt, "markdown") != 0) {
        set_err(out_code, out_msg, msg_sz, 1002, "format must be json or markdown");
        return -1;
    }

    ai_memory_distill_flush_pending(pool);
    csilk_json_t* list = mf_ai_memory_repo_list_ex(pool, user_id, true, true, NULL, "all", NULL);
    if (!list) {
        set_err(out_code, out_msg, msg_sz, 500, "Failed to export memories");
        return -1;
    }

    char today[32];
    local_today_s(today);
    size_t cnt = csilk_json_array_size(list);

    if (strcmp(fmt, "markdown") == 0) {
        md_buf_t md = {0};
        char     hdr[128];
        snprintf(
            hdr, sizeof(hdr), "# pico-agent AI long-term memory export (%s)\n\n%zu memories\n\n", today, cnt);
        if (md_append(&md, hdr) != 0) {
            csilk_json_free(list);
            free(md.data);
            set_err(out_code, out_msg, msg_sz, 500, "Out of memory");
            return -1;
        }
        const char* kinds[4] = {"profile", "preference", "rule", "fact"};
        for (int k = 0; k < 4; k++) {
            bool wrote_sec = false;
            for (size_t i = 0; i < cnt; i++) {
                const csilk_json_t* row = csilk_json_array_get(list, i);
                const char*         rk = row ? csilk_json_get_string(row, "kind") : NULL;
                if (!rk || strcmp(rk, kinds[k]) != 0) {
                    continue;
                }
                if (!wrote_sec) {
                    char sec[64];
                    snprintf(sec, sizeof(sec), "## %s\n\n", kinds[k]);
                    (void)md_append(&md, sec);
                    wrote_sec = true;
                }
                const char* title = csilk_json_get_string(row, "title");
                const char* mkey = csilk_json_get_string(row, "memory_key");
                const char* content = csilk_json_get_string(row, "content");
                const char* status = csilk_json_get_string(row, "status");
                char        line[1600];
                snprintf(line,
                         sizeof(line),
                         "- **%s** (`%s`, status=%s%s%s): %s\n",
                         (title && title[0]) ? title : (mkey ? mkey : ""),
                         mkey ? mkey : "",
                         status ? status : "active",
                         db_get_int(row, "pinned") ? ", pinned" : "",
                         db_get_int(row, "locked") ? ", locked" : "",
                         content ? content : "");
                if (md_append(&md, line) != 0) {
                    csilk_json_free(list);
                    free(md.data);
                    set_err(out_code, out_msg, msg_sz, 500, "Out of memory");
                    return -1;
                }
            }
            if (wrote_sec) {
                (void)md_append(&md, "\n");
            }
        }
        csilk_json_free(list);
        if (out_markdown) {
            *out_markdown = md.data ? md.data : strdup("# pico-agent AI long-term memory export\n");
        } else {
            free(md.data);
        }
        set_err(out_code, out_msg, msg_sz, 0, "ok");
        return 0;
    }

    csilk_json_t* doc = csilk_json_object();
    csilk_json_add_int(doc, "version", 1);
    csilk_json_add_string(doc, "exported_at", today);
    csilk_json_add_number(doc, "count", (double)cnt);
    csilk_json_add_array(doc, "memories", list);
    if (out_json) {
        *out_json = doc;
    } else {
        csilk_json_free(doc);
    }
    set_err(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

int
mf_memory_usecase_import(csilk_db_pool_t*               pool,
                         int64_t             user_id,
                         const csilk_json_t* memories_arr,
                         const char*         conflict_mode,
                         csilk_json_t**      out_data,
                         int*                out_code,
                         char*               out_msg,
                         size_t              msg_sz)
{
    if (!pool || user_id <= 0 || !memories_arr || !csilk_json_is_array(memories_arr) || !out_data) {
        set_err(out_code, out_msg, msg_sz, 1002, "Please provide a valid memories array");
        return -1;
    }
    const char* mode = (conflict_mode && conflict_mode[0]) ? conflict_mode : "overwrite";
    if (strcmp(mode, "skip") != 0 && strcmp(mode, "overwrite") != 0) {
        set_err(out_code, out_msg, msg_sz, 1002, "conflict_mode must be skip or overwrite");
        return -1;
    }
    size_t n = csilk_json_array_size(memories_arr);
    if (n == 0 || n > IMPORT_MAX_ITEMS) {
        set_err(out_code, out_msg, msg_sz, 1002, "Import batch size must be between 1 and 100");
        return -1;
    }

    int           created = 0, updated = 0, skipped = 0, failed = 0;
    csilk_json_t* errors = csilk_json_array();

    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* item = csilk_json_array_get(memories_arr, i);
        if (!item || !csilk_json_is_object(item)) {
            failed++;
            continue;
        }
        const char* kind = csilk_json_get_string(item, "kind");
        const char* mkey = csilk_json_get_string(item, "memory_key");
        const char* title = csilk_json_get_string(item, "title");
        const char* content = csilk_json_get_string(item, "content");
        const char* exp = csilk_json_get_string(item, "expires_at");
        const char* req_status = csilk_json_get_string(item, "status");
        const char* ent_type = csilk_json_get_string(item, "linked_entity_type");
        int64_t     ent_id = db_get_int(item, "linked_entity_id");

        char norm_key[72];
        ai_user_memory_normalize_key(mkey, title ? title : content, norm_key, sizeof(norm_key));

        if (strcmp(mode, "skip") == 0) {
            csilk_json_t* exist =
                mf_ai_memory_repo_find_by_key(pool, user_id, norm_key);
            if (exist) {
                csilk_json_free(exist);
                skipped++;
                continue;
            }
        }

        mf_memory_save_cmd_t cmd = {0};
        cmd.user_id = user_id;
        cmd.kind = kind ? kind : "fact";
        cmd.memory_key = norm_key;
        cmd.title = title;
        cmd.content = content;
        cmd.source = "user";
        cmd.pinned =
            csilk_json_get(item, "pinned")
                ? (csilk_json_get_bool(item, "pinned") || db_get_int(item, "pinned") ? 1 : 0)
                : 0;
        cmd.enabled =
            csilk_json_get(item, "enabled")
                ? (csilk_json_get_bool(item, "enabled") || db_get_int(item, "enabled") ? 1 : 0)
                : 1;
        cmd.locked =
            csilk_json_get(item, "locked")
                ? (csilk_json_get_bool(item, "locked") || db_get_int(item, "locked") ? 1 : 0)
                : 0;
        cmd.expires_at = (exp && exp[0]) ? exp : NULL;
        cmd.linked_entity_type = (ent_type && ent_type[0]) ? ent_type : NULL;
        cmd.linked_entity_id = ent_id;

        csilk_json_t* saved = NULL;
        int           code = 0;
        char          err_s[160] = {0};
        if (mf_memory_usecase_save(pool, &cmd, &saved, &code, err_s, sizeof(err_s)) != 0) {
            failed++;
            csilk_json_array_append(errors, csilk_json_string_new(err_s));
            continue;
        }
        const char* act = csilk_json_get_string(saved, "action");
        int64_t     mid = db_get_int(saved, "id");
        if (act && strcmp(act, "updated") == 0) {
            updated++;
        } else {
            created++;
        }
        if (req_status &&
            (strcmp(req_status, "archived") == 0 || strcmp(req_status, "candidate") == 0) &&
            mid > 0) {
            mf_memory_update_cmd_t ucmd = {0};
            ucmd.user_id = user_id;
            ucmd.id = mid;
            ucmd.pinned = -1;
            ucmd.enabled = -1;
            ucmd.locked = -1;
            ucmd.status = req_status;
            csilk_json_t* ures = NULL;
            if (mf_memory_usecase_update(pool, &ucmd, &ures, NULL, NULL, 0) == 0 && ures) {
                csilk_json_free(ures);
            }
        }
        csilk_json_free(saved);
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_int(resp, "created", created);
    csilk_json_add_int(resp, "updated", updated);
    csilk_json_add_int(resp, "skipped", skipped);
    csilk_json_add_int(resp, "failed", failed);
    csilk_json_add_array(resp, "errors", errors);
    *out_data = resp;
    set_err(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

int
mf_memory_usecase_distill_session(csilk_db_pool_t*          pool,
                                  int64_t        user_id,
                                  int64_t        session_id,
                                  csilk_json_t** out_data,
                                  int*           out_code,
                                  char*          out_msg,
                                  size_t         msg_sz)
{
    if (!pool || user_id <= 0 || session_id <= 0 || !out_data) {
        set_err(out_code, out_msg, msg_sz, 1002, "Please provide a valid session_id");
        return -1;
    }
    ai_memory_distill_flush_pending(pool);
    csilk_json_t* sess = mf_ai_session_get(pool, user_id, session_id);
    if (!sess) {
        set_err(out_code, out_msg, msg_sz, 1003, "Session not found or access denied");
        return -1;
    }
    csilk_json_free(sess);

    int rc = ai_memory_distill_enqueue_session(pool, user_id, session_id);
    if (rc != 0) {
        set_err(out_code, out_msg, msg_sz, 500, "Distillation queue is busy, please retry later");
        return -1;
    }
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_bool(resp, "queued", true);
    csilk_json_add_int(resp, "session_id", session_id);
    *out_data = resp;
    set_err(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

static void
evaluate_entity_stale(csilk_db_pool_t*       pool,
                      int64_t     user_id,
                      const char* ent_type,
                      int64_t     ent_id,
                      char*       out_reason,
                      size_t      reason_sz)
{
    out_reason[0] = '\0';
    (void)pool;
    (void)user_id;
    (void)ent_type;
    (void)ent_id;
    (void)reason_sz;
    /* pico-agent: the platform core is unaware of business entities;
       entity validity checks are extended by the host platform via the memory entity link table. */
}

int
mf_memory_usecase_check_stale(csilk_db_pool_t*          pool,
                              int64_t        user_id,
                              csilk_json_t** out_data,
                              int*           out_code,
                              char*          out_msg,
                              size_t         msg_sz)
{
    if (!pool || user_id <= 0 || !out_data) {
        set_err(out_code, out_msg, msg_sz, 1002, "Invalid parameter");
        return -1;
    }
    csilk_json_t* list =
        mf_ai_memory_repo_list_ex(pool, user_id, true, true, NULL, "active", NULL);
    if (!list) {
        set_err(out_code, out_msg, msg_sz, 500, "Failed to query long-term memories");
        return -1;
    }

    size_t        total = csilk_json_array_size(list);
    csilk_json_t* stale_arr = csilk_json_array();
    csilk_json_t* cold_arr = csilk_json_array();
    csilk_json_t* cold_ids = csilk_json_array();

    for (size_t i = 0; i < total; i++) {
        const csilk_json_t* row = csilk_json_array_get(list, i);
        if (!row) {
            continue;
        }
        int64_t     mid = db_get_int(row, "id");
        const char* kind = csilk_json_get_string(row, "kind");
        const char* title = csilk_json_get_string(row, "title");
        const char* ent_type = csilk_json_get_string(row, "linked_entity_type");
        int64_t     ent_id = db_get_int(row, "linked_entity_id");
        const char* prev_stale = csilk_json_get_string(row, "stale_reason");

        if (ent_type && ent_type[0] && ent_id > 0) {
            char reason[160] = {0};
            evaluate_entity_stale(pool, user_id, ent_type, ent_id, reason, sizeof(reason));
            if (strcmp(reason, prev_stale ? prev_stale : "") != 0) {
                (void)mf_ai_memory_repo_update_link_stale(
                    pool, user_id, mid, false, NULL, 0, true, reason);
            }
            if (reason[0]) {
                csilk_json_t* st = csilk_json_object();
                csilk_json_add_int(st, "id", mid);
                csilk_json_add_string(st, "title", title ? title : "");
                csilk_json_add_string(st, "linked_entity_type", ent_type);
                csilk_json_add_int(st, "linked_entity_id", ent_id);
                csilk_json_add_string(st, "stale_reason", reason);
                csilk_json_array_append(stale_arr, st);
            }
        }

        if (kind && strcmp(kind, "fact") == 0 && db_get_int(row, "pinned") == 0 &&
            db_get_int(row, "hit_count") == 0) {
            const char* ref_ts = csilk_json_get_string(row, "updated_at");
            if (!ref_ts || !ref_ts[0]) {
                ref_ts = csilk_json_get_string(row, "created_at");
            }
            int age_days = parse_ymd_days_old(ref_ts);
            if (age_days > COLD_FACT_DAYS_THRESHOLD) {
                csilk_json_array_append(cold_ids, csilk_json_number((double)mid));
                csilk_json_t* cd = csilk_json_object();
                csilk_json_add_int(cd, "id", mid);
                csilk_json_add_string(cd, "title", title ? title : "");
                csilk_json_add_int(cd, "age_days", age_days);
                csilk_json_array_append(cold_arr, cd);
            }
        }
    }

    csilk_json_free(list);

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_number(resp, "checked_count", (double)total);
    csilk_json_add_number(resp, "stale_count", (double)csilk_json_array_size(stale_arr));
    csilk_json_add_array(resp, "stale_memories", stale_arr);
    csilk_json_add_number(resp, "cold_count", (double)csilk_json_array_size(cold_arr));
    csilk_json_add_array(resp, "cold_memory_ids", cold_ids);
    csilk_json_add_array(resp, "cold_memories", cold_arr);
    *out_data = resp;
    set_err(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}
