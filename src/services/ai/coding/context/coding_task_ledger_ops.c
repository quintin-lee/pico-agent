#include "services/ai/coding/context/coding_task_ledger_internal.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* Per-path write lock map                                                    */
/* -------------------------------------------------------------------------- */

#define LEDGER_LOCK_SLOTS 64

typedef struct {
    bool            used;
    char            path[1024];
    pthread_mutex_t mu;
} ledger_lock_slot_t;

static pthread_mutex_t    s_lock_map_mu = PTHREAD_MUTEX_INITIALIZER;
static ledger_lock_slot_t s_lock_slots[LEDGER_LOCK_SLOTS];

static pthread_mutex_t*
lock_for_path(const char* path)
{
    pthread_mutex_lock(&s_lock_map_mu);
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char* p = (const unsigned char*)path; p && *p; p++) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    size_t idx = (size_t)(h % LEDGER_LOCK_SLOTS);
    for (size_t probe = 0; probe < LEDGER_LOCK_SLOTS; probe++) {
        ledger_lock_slot_t* slot = &s_lock_slots[(idx + probe) % LEDGER_LOCK_SLOTS];
        if (slot->used && strcmp(slot->path, path) == 0) {
            pthread_mutex_unlock(&s_lock_map_mu);
            return &slot->mu;
        }
        if (!slot->used) {
            slot->used = true;
            snprintf(slot->path, sizeof(slot->path), "%s", path);
            pthread_mutex_init(&slot->mu, NULL);
            pthread_mutex_unlock(&s_lock_map_mu);
            return &slot->mu;
        }
    }
    pthread_mutex_unlock(&s_lock_map_mu);
    return NULL;
}

bool
coding_task_ledger_mutate_locked(const char*                   path,
                                 coding_task_ledger_mutator_fn fn,
                                 void*                         ctx)
{
    if (!path || !path[0] || !fn) {
        return false;
    }
    pthread_mutex_t* mu = lock_for_path(path);
    if (!mu) {
        return false;
    }
    pthread_mutex_lock(mu);
    coding_task_ledger_t led;
    memset(&led, 0, sizeof(led));
    bool ok = coding_task_ledger_read_at(path, &led);
    if (ok) {
        ok = fn(&led, ctx);
        if (ok) {
            ok = coding_task_ledger_write_atomic(path, &led);
        }
    }
    coding_task_ledger_free(&led);
    pthread_mutex_unlock(mu);
    return ok;
}

/* -------------------------------------------------------------------------- */
/* Mutators                                                                   */
/* -------------------------------------------------------------------------- */

bool
coding_task_ledger_is_blank_or_dash(const char* s)
{
    return !s || !s[0] || strcmp(s, "-") == 0;
}

void
coding_task_ledger_record_log_ref(coding_task_ledger_t* led,
                                  const char*           task_id,
                                  const char*           log_path)
{
    if (!led || !task_id || !task_id[0] || coding_task_ledger_is_blank_or_dash(log_path)) {
        return;
    }
    /* remove existing ref with same task_id */
    size_t w = 0;
    for (size_t i = 0; i < led->task_log_count; i++) {
        if (strcmp(led->task_logs[i].task_id, task_id) != 0) {
            if (w != i) {
                led->task_logs[w] = led->task_logs[i];
            }
            w++;
        }
    }
    led->task_log_count = w;
    if (led->task_log_count >= CODING_TASK_LEDGER_MAX_LOGS) {
        size_t drop = led->task_log_count - (CODING_TASK_LEDGER_MAX_LOGS - 1);
        memmove(led->task_logs,
                led->task_logs + drop,
                (led->task_log_count - drop) * sizeof(led->task_logs[0]));
        led->task_log_count -= drop;
    }
    coding_task_log_ref_t* arr = (coding_task_log_ref_t*)realloc(
        led->task_logs, (led->task_log_count + 1) * sizeof(*arr));
    if (!arr) {
        return;
    }
    led->task_logs = arr;
    coding_task_log_ref_t* slot = &led->task_logs[led->task_log_count++];
    memset(slot, 0, sizeof(*slot));
    snprintf(slot->task_id, sizeof(slot->task_id), "%s", task_id);
    snprintf(slot->log_path, sizeof(slot->log_path), "%s", log_path);
}

typedef struct {
    const coding_task_running_t* task;
} upsert_ctx_t;

static bool
apply_upsert(coding_task_ledger_t* led, void* vctx)
{
    const coding_task_running_t* t = ((upsert_ctx_t*)vctx)->task;
    if (!t || !t->task_id[0]) {
        return false;
    }
    coding_task_ledger_record_log_ref(led, t->task_id, t->log_path);
    for (size_t i = 0; i < led->running_count; i++) {
        if (strcmp(led->running[i].task_id, t->task_id) == 0) {
            led->running[i] = *t;
            return true;
        }
    }
    coding_task_running_t* arr =
        (coding_task_running_t*)realloc(led->running, (led->running_count + 1) * sizeof(*arr));
    if (!arr) {
        return false;
    }
    led->running = arr;
    led->running[led->running_count++] = *t;
    return true;
}

bool
coding_task_ledger_upsert_running_at(const char* path, const coding_task_running_t* task)
{
    upsert_ctx_t ctx = {.task = task};
    return coding_task_ledger_mutate_locked(path, apply_upsert, &ctx);
}

typedef struct {
    const char* task_id;
    bool        removed;
} remove_ctx_t;

static bool
apply_remove(coding_task_ledger_t* led, void* vctx)
{
    remove_ctx_t* rc = (remove_ctx_t*)vctx;
    rc->removed = false;
    for (size_t i = 0; i < led->running_count; i++) {
        if (strcmp(led->running[i].task_id, rc->task_id) == 0) {
            memmove(&led->running[i],
                    &led->running[i + 1],
                    (led->running_count - i - 1) * sizeof(led->running[0]));
            led->running_count--;
            rc->removed = true;
            break;
        }
    }
    return true;
}

bool
coding_task_ledger_remove_running_at(const char* path, const char* task_id, bool* out_removed)
{
    if (out_removed) {
        *out_removed = false;
    }
    if (!task_id || !task_id[0]) {
        return false;
    }
    remove_ctx_t ctx = {.task_id = task_id, .removed = false};
    bool ok = coding_task_ledger_mutate_locked(path, apply_remove, &ctx);
    if (ok && out_removed) {
        *out_removed = ctx.removed;
    }
    return ok;
}

void
coding_task_ledger_append_pending_capped(coding_task_ledger_t*       led,
                                         const coding_task_closed_t* rec)
{
    /* Dedupe by task_id first. */
    for (size_t i = 0; i < led->pending_count; i++) {
        if (strcmp(led->pending[i].task_id, rec->task_id) == 0) {
            memmove(&led->pending[i],
                    &led->pending[i + 1],
                    (led->pending_count - i - 1) * sizeof(led->pending[0]));
            led->pending_count--;
            break;
        }
    }
    if (led->pending_count >= CODING_TASK_LEDGER_MAX_PENDING) {
        size_t drop = led->pending_count - (CODING_TASK_LEDGER_MAX_PENDING - 1);
        memmove(led->pending,
                led->pending + drop,
                (led->pending_count - drop) * sizeof(led->pending[0]));
        led->pending_count -= drop;
        led->dropped_closure_count += (uint32_t)drop;
    }
    coding_task_closed_t* arr =
        (coding_task_closed_t*)realloc(led->pending, (led->pending_count + 1) * sizeof(*arr));
    if (!arr) {
        return;
    }
    led->pending = arr;
    coding_task_closed_t* slot = &led->pending[led->pending_count++];
    *slot = *rec;
    char* tail = coding_task_ledger_truncate_tail_utf8(rec->incremental_tail,
                                                       CODING_TASK_LEDGER_TAIL_BYTES);
    if (tail) {
        snprintf(slot->incremental_tail, sizeof(slot->incremental_tail), "%s", tail);
        free(tail);
    } else {
        slot->incremental_tail[0] = '\0';
    }
}

typedef struct {
    const coding_task_closed_t* record;
} closed_ctx_t;

static bool
apply_closed(coding_task_ledger_t* led, void* vctx)
{
    const coding_task_closed_t* rec = ((closed_ctx_t*)vctx)->record;
    if (!rec || !rec->task_id[0]) {
        return false;
    }
    coding_task_ledger_record_log_ref(led, rec->task_id, rec->log_path);
    for (size_t i = 0; i < led->running_count; i++) {
        if (strcmp(led->running[i].task_id, rec->task_id) == 0) {
            memmove(&led->running[i],
                    &led->running[i + 1],
                    (led->running_count - i - 1) * sizeof(led->running[0]));
            led->running_count--;
            break;
        }
    }
    coding_task_ledger_append_pending_capped(led, rec);
    return true;
}

bool
coding_task_ledger_record_closed_at(const char* path, const coding_task_closed_t* record)
{
    closed_ctx_t ctx = {.record = record};
    return coding_task_ledger_mutate_locked(path, apply_closed, &ctx);
}

typedef struct {
    const char* current_boot_id;
    int64_t     now_ms;
    size_t      moved;
} reconcile_ctx_t;

static bool
apply_reconcile(coding_task_ledger_t* led, void* vctx)
{
    reconcile_ctx_t* rc = (reconcile_ctx_t*)vctx;
    rc->moved = 0;
    size_t                  keep = 0;
    coding_task_running_t*  stale = NULL;
    size_t                  stale_count = 0;
    for (size_t i = 0; i < led->running_count; i++) {
        coding_task_running_t* t = &led->running[i];
        if (rc->current_boot_id && strcmp(t->daemon_boot_id, rc->current_boot_id) == 0) {
            if (keep != i) {
                led->running[keep] = *t;
            }
            keep++;
        } else {
            coding_task_running_t* na =
                (coding_task_running_t*)realloc(stale, (stale_count + 1) * sizeof(*na));
            if (!na) {
                free(stale);
                return false;
            }
            stale = na;
            stale[stale_count++] = *t;
        }
    }
    led->running_count = keep;
    for (size_t i = 0; i < stale_count; i++) {
        coding_task_running_t* t = &stale[i];
        coding_task_closed_t   rec;
        memset(&rec, 0, sizeof(rec));
        snprintf(rec.task_id, sizeof(rec.task_id), "%s", t->task_id);
        snprintf(rec.kind, sizeof(rec.kind), "%s", t->kind);
        snprintf(rec.command, sizeof(rec.command), "%s", t->command);
        rec.close_reason = CODING_TASK_CLOSE_DAEMON_RESTARTED;
        int64_t dur = rc->now_ms > t->started_at_ms ? (rc->now_ms - t->started_at_ms) / 1000 : 0;
        rec.duration_secs = dur;
        snprintf(rec.log_path, sizeof(rec.log_path), "%s", t->log_path);
        char* tail = coding_task_ledger_read_log_tail_bounded(t->log_path,
                                                               CODING_TASK_LEDGER_TAIL_BYTES);
        if (tail) {
            snprintf(rec.incremental_tail, sizeof(rec.incremental_tail), "%s", tail);
            free(tail);
        }
        rec.has_exit_code = false;
        rec.exit_code = 0;
        rec.closed_at_ms = rc->now_ms;
        coding_task_ledger_record_log_ref(led, rec.task_id, rec.log_path);
        coding_task_ledger_append_pending_capped(led, &rec);
        rc->moved++;
    }
    free(stale);
    return true;
}

int
coding_task_ledger_reconcile_restart_at(const char* path,
                                        const char* current_boot_id,
                                        int64_t     now_ms,
                                        size_t*     out_moved)
{
    if (out_moved) {
        *out_moved = 0;
    }
    if (!path || !path[0] || !current_boot_id || !current_boot_id[0]) {
        return -1;
    }
    /* Fast check: all running tasks belong to the current boot. */
    coding_task_ledger_t probe;
    memset(&probe, 0, sizeof(probe));
    if (!coding_task_ledger_read_at(path, &probe)) {
        coding_task_ledger_free(&probe);
        return -1;
    }
    bool need = false;
    for (size_t i = 0; i < probe.running_count; i++) {
        if (strcmp(probe.running[i].daemon_boot_id, current_boot_id) != 0) {
            need = true;
            break;
        }
    }
    coding_task_ledger_free(&probe);
    if (!need) {
        return 0;
    }
    reconcile_ctx_t ctx = {.current_boot_id = current_boot_id, .now_ms = now_ms, .moved = 0};
    if (!coding_task_ledger_mutate_locked(path, apply_reconcile, &ctx)) {
        return -1;
    }
    if (out_moved) {
        *out_moved = ctx.moved;
    }
    return 0;
}

typedef struct {
    coding_task_closed_t* out;
    size_t                cap;
    size_t                count;
    uint32_t              dropped;
} take_result_t;

static bool
apply_take(coding_task_ledger_t* led, void* vctx)
{
    take_result_t* tr = (take_result_t*)vctx;
    tr->count = 0;
    tr->dropped = led->dropped_closure_count;
    size_t n = led->pending_count;
    if (n == 0 && led->dropped_closure_count == 0) {
        return true;
    }
    if (n > 0) {
        /* Snapshot before clearing. */
        coding_task_closed_t* snap = (coding_task_closed_t*)calloc(n, sizeof(*snap));
        if (!snap) {
            return false;
        }
        memcpy(snap, led->pending, n * sizeof(*snap));
        size_t copy = n < tr->cap ? n : tr->cap;
        if (tr->out && copy > 0) {
            memcpy(tr->out, snap, copy * sizeof(*snap));
        }
        if (copy > 0 && copy < n) {
            led->dropped_closure_count += (uint32_t)(n - copy);
            tr->dropped = led->dropped_closure_count;
        }
        tr->count = copy;
        free(snap);
    }
    led->pending_count = 0;
    led->dropped_closure_count = 0;
    return true;
}

bool
coding_task_ledger_take_pending_at(const char*           path,
                                   coding_task_closed_t* out,
                                   size_t                cap,
                                   size_t*               out_count,
                                   uint32_t*             out_dropped)
{
    if (out_count) {
        *out_count = 0;
    }
    if (out_dropped) {
        *out_dropped = 0;
    }
    if (!path || !path[0]) {
        return false;
    }
    /* Fast skip when empty/no dropped. */
    coding_task_ledger_t probe;
    memset(&probe, 0, sizeof(probe));
    if (!coding_task_ledger_read_at(path, &probe)) {
        coding_task_ledger_free(&probe);
        return false;
    }
    bool empty = (probe.pending_count == 0 && probe.dropped_closure_count == 0);
    coding_task_ledger_free(&probe);
    if (empty) {
        return true;
    }
    take_result_t tr = {.out = out, .cap = cap};
    if (!coding_task_ledger_mutate_locked(path, apply_take, &tr)) {
        return false;
    }
    if (out_count) {
        *out_count = tr.count;
    }
    if (out_dropped) {
        *out_dropped = tr.dropped;
    }
    return true;
}
