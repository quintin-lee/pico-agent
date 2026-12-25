#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/memory_distill_internal.h"
#include "services/ai/memory/memory_distill_priv.h"
#include "application/ai/config_provider.h"
#include "common/ai_config.h"
#include "common/db.h"
#include "common/http_safety.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "services/ai/memory/memory_ranker.h"
#include "services/ai/memory/user_memory.h"
#include "services/ai/model/provider.h"
#include "services/ai/tools/mask.h"
#include <stdio.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define DISTILL_QUEUE_CAP 32
#define DISTILL_PENDING_CAP 32
#define DISTILL_INFLIGHT_CAP 64

typedef struct {
    bool          used;
    int64_t       user_id;
    int64_t       session_id;
    csilk_json_t* items; /* array */
} distill_pending_t;

typedef struct {
    memory_distill_task_t* queue[DISTILL_QUEUE_CAP];
    size_t                 head;
    size_t                 tail;
    size_t                 count;
    pthread_mutex_t        lock;
    pthread_cond_t         not_empty;
    bool                   shutdown;
    bool                   initialized;
    pthread_t              worker;
    bool                   worker_started;
} distill_pool_t;

static distill_pool_t    s_pool = {.lock = PTHREAD_MUTEX_INITIALIZER,
                                   .not_empty = PTHREAD_COND_INITIALIZER};
static distill_pending_t s_pending[DISTILL_PENDING_CAP];
static pthread_mutex_t   s_pending_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t           s_inflight[DISTILL_INFLIGHT_CAP];
static pthread_mutex_t   s_inflight_lock = PTHREAD_MUTEX_INITIALIZER;

bool
memory_distill_priv_pool_ready(void)
{
    pthread_mutex_lock(&s_pool.lock);
    bool ready = s_pool.initialized && !s_pool.shutdown;
    pthread_mutex_unlock(&s_pool.lock);
    return ready;
}

bool
memory_distill_priv_inflight_acquire(int64_t session_id)
{
    if (session_id <= 0) {
        return false;
    }
    pthread_mutex_lock(&s_inflight_lock);
    ssize_t free_slot = -1;
    for (size_t i = 0; i < DISTILL_INFLIGHT_CAP; i++) {
        if (s_inflight[i] == session_id) {
            pthread_mutex_unlock(&s_inflight_lock);
            return false;
        }
        if (s_inflight[i] == 0 && free_slot < 0) {
            free_slot = (ssize_t)i;
        }
    }
    if (free_slot >= 0) {
        s_inflight[free_slot] = session_id;
        pthread_mutex_unlock(&s_inflight_lock);
        return true;
    }
    pthread_mutex_unlock(&s_inflight_lock);
    return false;
}

void
memory_distill_priv_inflight_release(int64_t session_id)
{
    pthread_mutex_lock(&s_inflight_lock);
    for (size_t i = 0; i < DISTILL_INFLIGHT_CAP; i++) {
        if (s_inflight[i] == session_id) {
            s_inflight[i] = 0;
            break;
        }
    }
    pthread_mutex_unlock(&s_inflight_lock);
}

void
memory_distill_priv_task_destroy(memory_distill_task_t* t)
{
    if (!t) {
        return;
    }
    explicit_bzero(t->api_key, sizeof(t->api_key));
    free(t->user_prompt);
    free(t);
}

bool
memory_distill_priv_queue_push(memory_distill_task_t* t)
{
    if (!t) {
        return false;
    }
    pthread_mutex_lock(&s_pool.lock);
    if (!s_pool.initialized || s_pool.shutdown || s_pool.count >= DISTILL_QUEUE_CAP) {
        pthread_mutex_unlock(&s_pool.lock);
        return false;
    }
    s_pool.queue[s_pool.tail] = t;
    s_pool.tail = (s_pool.tail + 1) % DISTILL_QUEUE_CAP;
    s_pool.count++;
    pthread_cond_signal(&s_pool.not_empty);
    pthread_mutex_unlock(&s_pool.lock);
    return true;
}

static void
stage_distill_result(int64_t user_id, int64_t session_id, csilk_json_t* items)
{
    if (!items || csilk_json_array_size(items) == 0) {
        if (items) {
            csilk_json_free(items);
        }
        return;
    }
    pthread_mutex_lock(&s_pending_lock);
    size_t slot = DISTILL_PENDING_CAP;
    for (size_t i = 0; i < DISTILL_PENDING_CAP; i++) {
        if (!s_pending[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < DISTILL_PENDING_CAP) {
        s_pending[slot].used = true;
        s_pending[slot].user_id = user_id;
        s_pending[slot].session_id = session_id;
        s_pending[slot].items = items;
        items = NULL;
    }
    pthread_mutex_unlock(&s_pending_lock);
    if (items) {
        csilk_json_free(items);
    }
}

static void
run_distill_task(memory_distill_task_t* t)
{
    csilk_ai_t* inst =
        csilk_ai_new(t->dname, t->api_key, t->base_url[0] ? t->base_url : NULL);
    explicit_bzero(t->api_key, sizeof(t->api_key));
    if (!inst) {
        memory_distill_priv_inflight_release(t->session_id);
        memory_distill_priv_task_destroy(t);
        return;
    }
    csilk_ai_message_t msgs[2] = {
        {.role = "system",
         .content =
             "Extract stable, cross-session profile/preference/rule/fact items (skip casual chat and one-off tasks). Compare with [Existing long-term memories]: skip duplicates; if revising/conflicting, use op:\"update\" or \"conflict\" with the same memory_key; else op:\"create\". Output ONLY a JSON array (max 3 items, or []): fields kind(profile|preference|rule|fact), op(create|update|conflict), memory_key(English slug), title, content(<=200 chars), confidence(0~1), evidence(<=60 chars), expires_at(YYYY-MM-DD or \"\")."},
        {.role = "user", .content = t->user_prompt},
    };
    csilk_ai_chat_request_t req = {
        .model = t->model,
        .messages = msgs,
        .message_count = 2,
        .temperature = 0.1,
        .max_tokens = 1024,
        .stream = 0,
        .timeout_ms = 60000,
    };
    csilk_ai_chat_response_t res = {0};
    if (csilk_ai_chat(inst, &req, &res) == 0 && res.content && res.content[0]) {
        csilk_json_t* items = ai_memory_distill_parse_response(res.content);
        if (items) {
            stage_distill_result(t->user_id, t->session_id, items);
        }
    }
    csilk_ai_chat_response_free(&res);
    csilk_ai_free(inst);
    memory_distill_priv_inflight_release(t->session_id);
    memory_distill_priv_task_destroy(t);
}

static void*
distill_worker_entry(void* arg)
{
    (void)arg;
    while (1) {
        pthread_mutex_lock(&s_pool.lock);
        while (!s_pool.shutdown && s_pool.count == 0) {
            pthread_cond_wait(&s_pool.not_empty, &s_pool.lock);
        }
        if (s_pool.shutdown) {
            pthread_mutex_unlock(&s_pool.lock);
            break;
        }
        memory_distill_task_t* t = s_pool.queue[s_pool.head];
        s_pool.head = (s_pool.head + 1) % DISTILL_QUEUE_CAP;
        s_pool.count--;
        pthread_mutex_unlock(&s_pool.lock);
        if (t) {
            run_distill_task(t);
        }
    }
    return NULL;
}

void
ai_memory_distill_pool_init(void)
{
    pthread_mutex_lock(&s_pool.lock);
    if (s_pool.initialized) {
        pthread_mutex_unlock(&s_pool.lock);
        return;
    }
    s_pool.shutdown = false;
    s_pool.head = 0;
    s_pool.tail = 0;
    s_pool.count = 0;
    s_pool.worker_started = (pthread_create(&s_pool.worker, NULL, distill_worker_entry, NULL) == 0);
    s_pool.initialized = s_pool.worker_started;
    pthread_mutex_unlock(&s_pool.lock);
}

void
ai_memory_distill_pool_shutdown(void)
{
    pthread_mutex_lock(&s_pool.lock);
    if (!s_pool.initialized) {
        pthread_mutex_unlock(&s_pool.lock);
        return;
    }
    s_pool.shutdown = true;
    bool join_w = s_pool.worker_started;
    s_pool.worker_started = false;
    pthread_cond_broadcast(&s_pool.not_empty);
    pthread_mutex_unlock(&s_pool.lock);
    if (join_w) {
        pthread_join(s_pool.worker, NULL);
    }
    pthread_mutex_lock(&s_pool.lock);
    while (s_pool.count > 0) {
        memory_distill_task_t* t = s_pool.queue[s_pool.head];
        s_pool.head = (s_pool.head + 1) % DISTILL_QUEUE_CAP;
        s_pool.count--;
        if (t) {
            memory_distill_priv_inflight_release(t->session_id);
            memory_distill_priv_task_destroy(t);
        }
    }
    s_pool.initialized = false;
    pthread_mutex_unlock(&s_pool.lock);

    pthread_mutex_lock(&s_pending_lock);
    for (size_t i = 0; i < DISTILL_PENDING_CAP; i++) {
        if (s_pending[i].used) {
            csilk_json_free(s_pending[i].items);
            s_pending[i].items = NULL;
            s_pending[i].used = false;
        }
    }
    pthread_mutex_unlock(&s_pending_lock);
}

void
ai_memory_distill_flush_pending(csilk_db_pool_t* pool)
{
    if (!pool) {
        return;
    }
    distill_pending_t local[DISTILL_PENDING_CAP];
    size_t            cnt = 0;
    pthread_mutex_lock(&s_pending_lock);
    for (size_t i = 0; i < DISTILL_PENDING_CAP; i++) {
        if (s_pending[i].used) {
            local[cnt++] = s_pending[i];
            s_pending[i].used = false;
            s_pending[i].items = NULL;
        }
    }
    pthread_mutex_unlock(&s_pending_lock);

    for (size_t i = 0; i < cnt; i++) {
        mf_memory_distill_flush_items(
            pool, local[i].user_id, local[i].session_id, local[i].items);
        csilk_json_free(local[i].items);
    }
}

void
ai_memory_distill_stage_test_items(int64_t       user_id,
                                   int64_t       session_id,
                                   csilk_json_t* items)
{
    stage_distill_result(user_id, session_id, items);
}
