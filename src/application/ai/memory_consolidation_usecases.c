#include "application/ai/memory_usecases.h"
#include "common/db.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/memory_merge.h"
#include "services/ai/memory/memory_ranker.h"
#include "services/ai/memory/memory_sync.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FACT_DECAY_ARCHIVE_DAYS 90.0
#define PREF_DECAY_ARCHIVE_DAYS 180.0
#define CANDIDATE_EXPIRE_DAYS 30
#define MAX_CONSOLIDATE_USER_LOCKS 64

static pthread_mutex_t s_user_lock_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_user_lock_cv = PTHREAD_COND_INITIALIZER;
static int64_t         s_active_user_locks[MAX_CONSOLIDATE_USER_LOCKS];
static size_t          s_active_user_lock_cnt = 0;

static void
acquire_user_consolidation_lock(int64_t user_id)
{
    pthread_mutex_lock(&s_user_lock_mu);
    for (;;) {
        bool busy = false;
        for (size_t i = 0; i < s_active_user_lock_cnt; i++) {
            if (s_active_user_locks[i] == user_id) {
                busy = true;
                break;
            }
        }
        if (!busy && s_active_user_lock_cnt < MAX_CONSOLIDATE_USER_LOCKS) {
            s_active_user_locks[s_active_user_lock_cnt++] = user_id;
            pthread_mutex_unlock(&s_user_lock_mu);
            return;
        }
        pthread_cond_wait(&s_user_lock_cv, &s_user_lock_mu);
    }
}

static void
release_user_consolidation_lock(int64_t user_id)
{
    pthread_mutex_lock(&s_user_lock_mu);
    for (size_t i = 0; i < s_active_user_lock_cnt; i++) {
        if (s_active_user_locks[i] == user_id) {
            s_active_user_locks[i] = s_active_user_locks[--s_active_user_lock_cnt];
            s_active_user_locks[s_active_user_lock_cnt] = 0;
            break;
        }
    }
    pthread_cond_broadcast(&s_user_lock_cv);
    pthread_mutex_unlock(&s_user_lock_mu);
}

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

static bool
should_decay_active_row(const csilk_json_t* row)
{
    if (!row) {
        return false;
    }
    const char* source = csilk_json_get_string(row, "source");
    if (!source || strcmp(source, "ai") != 0) {
        return false;
    }
    if (db_get_int(row, "pinned") != 0 || db_get_int(row, "locked") != 0) {
        return false;
    }
    const char* kind = csilk_json_get_string(row, "kind");
    if (!kind) {
        return false;
    }
    double threshold = 0.0;
    if (strcmp(kind, "fact") == 0) {
        threshold = FACT_DECAY_ARCHIVE_DAYS;
    } else if (strcmp(kind, "preference") == 0) {
        threshold = PREF_DECAY_ARCHIVE_DAYS;
    } else {
        return false;
    }
    int     raw_days = ai_memory_days_since_activity(csilk_json_get_string(row, "last_hit_at"),
                                                     csilk_json_get_string(row, "updated_at"),
                                                     csilk_json_get_string(row, "created_at"));
    int64_t hits = db_get_int(row, "hit_count");
    double  eff_age = ai_memory_effective_age_days(raw_days, hits);
    return eff_age > threshold;
}

static bool
should_expire_candidate_row(const csilk_json_t* row)
{
    if (!row) {
        return false;
    }
    const char* source = csilk_json_get_string(row, "source");
    if (!source || strcmp(source, "ai") != 0) {
        return false;
    }
    if (db_get_int(row, "pinned") != 0 || db_get_int(row, "locked") != 0) {
        return false;
    }
    int raw_days = ai_memory_days_since_activity(
        NULL, csilk_json_get_string(row, "updated_at"), csilk_json_get_string(row, "created_at"));
    return raw_days > CANDIDATE_EXPIRE_DAYS;
}

static int
archive_rows_with_reason(csilk_db_pool_t*               pool,
                         int64_t             user_id,
                         const csilk_json_t* list,
                         bool                is_candidate,
                         bool                dry_run,
                         csilk_json_t*       archived_ids,
                         int*                out_count)
{
    *out_count = 0;
    if (!list || !csilk_json_is_array(list)) {
        return 0;
    }
    size_t n = csilk_json_array_size(list);
    if (n == 0) {
        return 0;
    }
    const char* reason = is_candidate ? "candidate_expired" : "decay_unused";

    if (dry_run) {
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* row = csilk_json_array_get(list, i);
            bool                hit =
                is_candidate ? should_expire_candidate_row(row) : should_decay_active_row(row);
            if (hit) {
                int64_t mid = db_get_int(row, "id");
                if (mid > 0) {
                    csilk_json_array_append(archived_ids, csilk_json_number((double)mid));
                    (*out_count)++;
                }
            }
        }
        return 0;
    }

    csilk_db_pool_t* db = pool;
    db_tx_scope_t    scope;
    bool             tx_open = false;
    int              cnt = 0;

    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* row = csilk_json_array_get(list, i);
        bool hit = is_candidate ? should_expire_candidate_row(row) : should_decay_active_row(row);
        if (!hit) {
            continue;
        }
        int64_t mid = db_get_int(row, "id");
        if (mid <= 0) {
            continue;
        }
        if (!tx_open) {
            if (db_tx_scope_begin(db, "memory_decay_archive", &scope) != 0) {
                return -1;
            }
            tx_open = true;
        }
        if (mf_ai_memory_repo_archive_with_meta(pool, user_id, mid, reason, 0) != 0) {
            db_tx_scope_rollback(db, &scope);
            return -1;
        }
        if (!is_candidate &&
            mf_ai_memory_outbox_enqueue(pool, user_id, mid, "delete", "{}") != 0) {
            db_tx_scope_rollback(db, &scope);
            return -1;
        }
        csilk_json_array_append(archived_ids, csilk_json_number((double)mid));
        cnt++;
    }

    if (tx_open && db_tx_scope_commit(db, &scope) != 0) {
        db_tx_scope_rollback(db, &scope);
        return -1;
    }
    *out_count = cnt;
    return 0;
}

int
mf_memory_usecase_consolidate(csilk_db_pool_t*          pool,
                              int64_t        user_id,
                              bool           dry_run,
                              csilk_json_t** out_data,
                              int*           out_code,
                              char*          out_msg,
                              size_t         msg_sz)
{
    if (!pool || user_id <= 0 || !out_data) {
        set_err(out_code, out_msg, msg_sz, 1002, "Invalid parameter");
        return -1;
    }
    if (!dry_run) {
        acquire_user_consolidation_lock(user_id);
    }
    ai_memory_sync_flush_completions(pool);
    ai_memory_distill_flush_pending(pool);

    size_t expired = 0;
    if (!dry_run) {
        csilk_db_pool_t* db = pool;
        db_tx_scope_t    scope;
        if (db_tx_scope_begin(db, "memory_consolidate_expired", &scope) != 0) {
            release_user_consolidation_lock(user_id);
            set_err(out_code, out_msg, msg_sz, 500, "Failed to start transaction");
            return -1;
        }
        int64_t mids[64] = {0};
        if (mf_ai_memory_repo_archive_expired_for_user(pool, user_id, mids, 64, &expired) != 0) {
            db_tx_scope_rollback(db, &scope);
            release_user_consolidation_lock(user_id);
            set_err(out_code, out_msg, msg_sz, 500, "Failed to clean up expired memories");
            return -1;
        }
        for (size_t i = 0; i < expired; i++) {
            if (mf_ai_memory_outbox_enqueue(pool, user_id, mids[i], "delete", "{}") != 0) {
                db_tx_scope_rollback(db, &scope);
                release_user_consolidation_lock(user_id);
                set_err(out_code, out_msg, msg_sz, 500, "Failed to enqueue expired memory sync");
                return -1;
            }
        }
        if (db_tx_scope_commit(db, &scope) != 0) {
            db_tx_scope_rollback(db, &scope);
            release_user_consolidation_lock(user_id);
            set_err(out_code, out_msg, msg_sz, 500, "Failed to commit expired memory transaction");
            return -1;
        }
    }

    csilk_json_t* active_list =
        mf_ai_memory_repo_list_ex(pool, user_id, false, false, NULL, "active", NULL);
    csilk_json_t* cand_list =
        mf_ai_memory_repo_list_ex(pool, user_id, true, true, NULL, "candidate", NULL);
    if (!active_list || !cand_list) {
        if (active_list) {
            csilk_json_free(active_list);
        }
        if (cand_list) {
            csilk_json_free(cand_list);
        }
        if (!dry_run) {
            release_user_consolidation_lock(user_id);
        }
        set_err(out_code, out_msg, msg_sz, 500, "Failed to query long-term memories");
        return -1;
    }

    size_t checked_count = csilk_json_array_size(active_list) + csilk_json_array_size(cand_list);
    csilk_json_t* archived_ids = csilk_json_array();
    csilk_json_t* merges_arr = csilk_json_array();
    int           decayed_count = 0;
    int           cand_expired_count = 0;
    int           merged_clusters = 0;
    int           merged_archived_count = 0;

    int rc1 = archive_rows_with_reason(
        pool, user_id, active_list, false, dry_run, archived_ids, &decayed_count);
    int rc2 = archive_rows_with_reason(
        pool, user_id, cand_list, true, dry_run, archived_ids, &cand_expired_count);

    csilk_json_free(active_list);
    csilk_json_free(cand_list);

    if (rc1 != 0 || rc2 != 0) {
        csilk_json_free(archived_ids);
        csilk_json_free(merges_arr);
        if (!dry_run) {
            release_user_consolidation_lock(user_id);
        }
        set_err(out_code, out_msg, msg_sz, 500, "Failed to archive decayed memories");
        return -1;
    }

    if (mf_memory_merge_run_for_user(pool,
                                     user_id,
                                     dry_run,
                                     &merged_clusters,
                                     &merged_archived_count,
                                     archived_ids,
                                     merges_arr) != 0) {
        csilk_json_free(archived_ids);
        csilk_json_free(merges_arr);
        if (!dry_run) {
            release_user_consolidation_lock(user_id);
        }
        set_err(out_code, out_msg, msg_sz, 500, "Failed to auto-merge similar memories");
        return -1;
    }

    if (!dry_run) {
        if (expired > 0 || decayed_count > 0 || merged_archived_count > 0) {
            ai_memory_sync_kick(pool);
        }
        release_user_consolidation_lock(user_id);
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_number(resp, "checked_count", (double)checked_count);
    csilk_json_add_int(resp, "decayed_count", decayed_count);
    csilk_json_add_int(resp, "candidate_expired_count", cand_expired_count);
    csilk_json_add_int(resp, "merged_clusters", merged_clusters);
    csilk_json_add_int(resp, "merged_archived_count", merged_archived_count);
    csilk_json_add_array(resp, "archived_ids", archived_ids);
    csilk_json_add_array(resp, "merges", merges_arr);
    *out_data = resp;
    set_err(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

void
mf_memory_usecase_run_scheduled_consolidation(csilk_db_pool_t* pool)
{
    if (!pool) {
        return;
    }
    static pthread_mutex_t s_consolidate_lock = PTHREAD_MUTEX_INITIALIZER;
    static time_t          s_last_consolidate_sweep = 0;
    time_t                 now = time(NULL);
    bool                   do_sweep = false;

    pthread_mutex_lock(&s_consolidate_lock);
    if (s_last_consolidate_sweep == 0 || (now - s_last_consolidate_sweep) >= 86400) {
        s_last_consolidate_sweep = now;
        do_sweep = true;
    }
    pthread_mutex_unlock(&s_consolidate_lock);
    if (!do_sweep) {
        return;
    }

    int64_t after_uid = 0;
    for (;;) {
        csilk_json_t* users =
            mf_ai_memory_repo_list_consolidation_users_after(pool, after_uid, 32);
        if (!users || !csilk_json_is_array(users)) {
            if (users) {
                csilk_json_free(users);
            }
            break;
        }
        size_t un = csilk_json_array_size(users);
        if (un == 0) {
            csilk_json_free(users);
            break;
        }
        int64_t batch_last_uid = after_uid;
        for (size_t i = 0; i < un; i++) {
            int64_t uid = db_get_int(csilk_json_array_get(users, i), "user_id");
            if (uid > batch_last_uid) {
                batch_last_uid = uid;
            }
            if (uid > 0) {
                csilk_json_t* cr = NULL;
                if (mf_memory_usecase_consolidate(pool, uid, false, &cr, NULL, NULL, 0) == 0 &&
                    cr) {
                    csilk_json_free(cr);
                }
            }
        }
        csilk_json_free(users);
        if (un < 32 || batch_last_uid <= after_uid) {
            break;
        }
        after_uid = batch_last_uid;
    }
}
