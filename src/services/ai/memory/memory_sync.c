#include "services/ai/memory/memory_sync.h"
#include "services/ai/memory/memory_sync_internal.h"
#include "services/ai/memory/memory_sync_priv.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "services/ai/memory/embedding_cache.h"
#include "services/ai/memory/embedding_client.h"
#include "services/ai/memory/embedding_internal.h"
#include "services/ai/memory/qdrant_internal.h"
#include "services/ai/memory/vector_store.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define SYNC_QUEUE_CAP 256
#define SYNC_COMPLETION_CAP MEMORY_SYNC_PRIV_COMPLETION_CAP
#define SYNC_INFLIGHT_CAP 256

typedef struct {
    sync_task_t*    queue[SYNC_QUEUE_CAP];
    size_t          head;
    size_t          tail;
    size_t          count;
    pthread_mutex_t lock;
    pthread_cond_t  not_empty;
    bool            shutdown;
    atomic_bool     abort_flag;
    bool            initialized;
    pthread_t       worker;
    bool            worker_started;
} sync_pool_t;

static sync_pool_t       s_pool = {.lock = PTHREAD_MUTEX_INITIALIZER,
                                   .not_empty = PTHREAD_COND_INITIALIZER,
                                   .initialized = false,
                                   .shutdown = false};
static sync_completion_t s_completions[SYNC_COMPLETION_CAP];
static pthread_mutex_t   s_comp_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t           s_inflight_ids[SYNC_INFLIGHT_CAP];
static pthread_mutex_t   s_inflight_lock = PTHREAD_MUTEX_INITIALIZER;

void
memory_sync_priv_task_destroy(sync_task_t* t)
{
    if (!t) {
        return;
    }
    explicit_bzero(&t->vcfg, sizeof(t->vcfg));
    ai_embedding_endpoint_clear(&t->ep);
    free(t->payload_json);
    free(t);
}

bool
memory_sync_priv_inflight_try_acquire(int64_t outbox_id)
{
    if (outbox_id <= 0) {
        return false;
    }
    pthread_mutex_lock(&s_inflight_lock);
    ssize_t free_idx = -1;
    for (size_t i = 0; i < SYNC_INFLIGHT_CAP; i++) {
        if (s_inflight_ids[i] == outbox_id) {
            pthread_mutex_unlock(&s_inflight_lock);
            return false;
        }
        if (s_inflight_ids[i] == 0 && free_idx < 0) {
            free_idx = (ssize_t)i;
        }
    }
    if (free_idx >= 0) {
        s_inflight_ids[free_idx] = outbox_id;
        pthread_mutex_unlock(&s_inflight_lock);
        return true;
    }
    pthread_mutex_unlock(&s_inflight_lock);
    return false;
}

void
memory_sync_priv_inflight_release(int64_t outbox_id)
{
    pthread_mutex_lock(&s_inflight_lock);
    for (size_t i = 0; i < SYNC_INFLIGHT_CAP; i++) {
        if (s_inflight_ids[i] == outbox_id) {
            s_inflight_ids[i] = 0;
            break;
        }
    }
    pthread_mutex_unlock(&s_inflight_lock);
}

static size_t
count_inflight(void)
{
    size_t cnt = 0;
    pthread_mutex_lock(&s_inflight_lock);
    for (size_t i = 0; i < SYNC_INFLIGHT_CAP; i++) {
        if (s_inflight_ids[i] != 0) {
            cnt++;
        }
    }
    pthread_mutex_unlock(&s_inflight_lock);
    return cnt;
}

static size_t
count_pending_completions(void)
{
    size_t cnt = 0;
    pthread_mutex_lock(&s_comp_lock);
    for (size_t i = 0; i < SYNC_COMPLETION_CAP; i++) {
        if (s_completions[i].used) {
            cnt++;
        }
    }
    pthread_mutex_unlock(&s_comp_lock);
    return cnt;
}

size_t
memory_sync_priv_reserved_count(void)
{
    return count_pending_completions() + count_inflight();
}

bool
memory_sync_priv_queue_push(sync_task_t* t)
{
    if (!t) {
        return false;
    }
    pthread_mutex_lock(&s_pool.lock);
    if (!s_pool.initialized || s_pool.shutdown || s_pool.count >= SYNC_QUEUE_CAP) {
        pthread_mutex_unlock(&s_pool.lock);
        return false;
    }
    s_pool.queue[s_pool.tail] = t;
    s_pool.tail = (s_pool.tail + 1) % SYNC_QUEUE_CAP;
    s_pool.count++;
    pthread_cond_signal(&s_pool.not_empty);
    pthread_mutex_unlock(&s_pool.lock);
    return true;
}

static void
stage_completion(const sync_completion_t* c)
{
    pthread_mutex_lock(&s_comp_lock);
    size_t slot = SYNC_COMPLETION_CAP;
    for (size_t i = 0; i < SYNC_COMPLETION_CAP; i++) {
        if (s_completions[i].used && s_completions[i].outbox_id == c->outbox_id) {
            slot = i;
            break;
        }
        if (!s_completions[i].used && slot == SYNC_COMPLETION_CAP) {
            slot = i;
        }
    }
    if (slot < SYNC_COMPLETION_CAP) {
        s_completions[slot] = *c;
        s_completions[slot].used = true;
    }
    pthread_mutex_unlock(&s_comp_lock);
}

static void*
sync_worker_entry(void* arg)
{
    (void)arg;
    ai_embedding_thread_curl_init();
    mf_vector_store_thread_curl_init();
    ai_embedding_abort_bind(&s_pool.abort_flag);
    mf_qdrant_thread_abort_bind(&s_pool.abort_flag);
    ai_embedding_abort_set(false);
    mf_qdrant_thread_abort_set(false);
    while (1) {
        pthread_mutex_lock(&s_pool.lock);
        while (!s_pool.shutdown && s_pool.count == 0) {
            pthread_cond_wait(&s_pool.not_empty, &s_pool.lock);
        }
        if (s_pool.shutdown) {
            /* Shutdown path: set the thread-local abort flag so an in-flight curl transfer terminates
             * immediately at the next XFERINFO callback instead of blocking until TIMEOUT_MS. */
            ai_embedding_abort_set(true);
            mf_qdrant_thread_abort_set(true);
            pthread_mutex_unlock(&s_pool.lock);
            break;
        }
        sync_task_t* batch[16];
        size_t       bcnt = 0;
        batch[bcnt++] = s_pool.queue[s_pool.head];
        s_pool.head = (s_pool.head + 1) % SYNC_QUEUE_CAP;
        s_pool.count--;
        while (bcnt < 16 && s_pool.count > 0 &&
               ai_memory_sync_tasks_batch_compatible(batch[0], s_pool.queue[s_pool.head])) {
            batch[bcnt++] = s_pool.queue[s_pool.head];
            s_pool.head = (s_pool.head + 1) % SYNC_QUEUE_CAP;
            s_pool.count--;
        }
        pthread_mutex_unlock(&s_pool.lock);

        sync_completion_t comps[16];
        ai_memory_sync_execute_upsert_batch(batch, bcnt, comps);
        for (size_t i = 0; i < bcnt; i++) {
            stage_completion(&comps[i]);
            memory_sync_priv_inflight_release(batch[i]->outbox_id);
            memory_sync_priv_task_destroy(batch[i]);
        }
    }
    ai_embedding_abort_bind(NULL);
    mf_qdrant_thread_abort_bind(NULL);
    ai_embedding_thread_curl_cleanup();
    mf_vector_store_thread_curl_cleanup();
    return NULL;
}

void
ai_memory_sync_init(void)
{
    pthread_mutex_lock(&s_pool.lock);
    if (s_pool.initialized) {
        pthread_mutex_unlock(&s_pool.lock);
        return;
    }
    s_pool.shutdown = false;
    atomic_store_explicit(&s_pool.abort_flag, false, memory_order_release);
    s_pool.head = 0;
    s_pool.tail = 0;
    s_pool.count = 0;
    s_pool.worker_started = (pthread_create(&s_pool.worker, NULL, sync_worker_entry, NULL) == 0);
    s_pool.initialized = s_pool.worker_started;
    pthread_mutex_unlock(&s_pool.lock);
}

void
ai_memory_sync_shutdown(void)
{
    pthread_mutex_lock(&s_pool.lock);
    if (!s_pool.initialized) {
        pthread_mutex_unlock(&s_pool.lock);
        return;
    }
    s_pool.shutdown = true;
    /* Set the worker-scoped curl abort flag before notifying and joining, without affecting foreground threads */
    atomic_store_explicit(&s_pool.abort_flag, true, memory_order_release);
    bool join_w = s_pool.worker_started;
    s_pool.worker_started = false;
    pthread_cond_broadcast(&s_pool.not_empty);
    pthread_mutex_unlock(&s_pool.lock);

    if (join_w) {
        pthread_join(s_pool.worker, NULL);
    }

    pthread_mutex_lock(&s_pool.lock);
    while (s_pool.count > 0) {
        sync_task_t* t = s_pool.queue[s_pool.head];
        s_pool.head = (s_pool.head + 1) % SYNC_QUEUE_CAP;
        s_pool.count--;
        if (t) {
            memory_sync_priv_inflight_release(t->outbox_id);
            memory_sync_priv_task_destroy(t);
        }
    }
    s_pool.initialized = false;
    pthread_mutex_unlock(&s_pool.lock);

    pthread_mutex_lock(&s_comp_lock);
    memset(s_completions, 0, sizeof(s_completions));
    pthread_mutex_unlock(&s_comp_lock);
    ai_embedding_cache_reset();
}

void
memory_sync_priv_apply_completion_to_db(csilk_db_pool_t* pool, const sync_completion_t* c)
{
    if (c->success) {
        mf_ai_memory_outbox_delete(pool, c->outbox_id);
        if (strcmp(c->op, "upsert") == 0 && c->memory_id > 0 && c->dim > 0) {
            mf_ai_memory_repo_mark_embedded(pool, c->memory_id, c->model, c->dim);
        }
    } else {
        mf_ai_memory_outbox_mark_failed(pool, c->outbox_id, c->error_msg);
    }
}

void
ai_memory_sync_flush_completions(csilk_db_pool_t* pool)
{
    if (!pool) {
        return;
    }
    sync_completion_t local[SYNC_COMPLETION_CAP];
    size_t            cnt = 0;

    pthread_mutex_lock(&s_comp_lock);
    for (size_t i = 0; i < SYNC_COMPLETION_CAP; i++) {
        if (s_completions[i].used) {
            local[cnt++] = s_completions[i];
            s_completions[i].used = false;
        }
    }
    pthread_mutex_unlock(&s_comp_lock);

    for (size_t i = 0; i < cnt; i++) {
        memory_sync_priv_apply_completion_to_db(pool, &local[i]);
    }
}
