#include "services/ai/memory/summary_internal.h"
#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/memory_sync.h"
#include "common/db.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "services/ai/ai_service.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int64_t session_id;
    int64_t user_id;
    bool    is_topic;
    char*   text;
    int     completion_tokens;
    time_t  created_at; /* Used by LRU to replace the oldest item */
} summary_pending_t;

static summary_pending_t s_pending[SUMMARY_PENDING_SLOTS];
static pthread_mutex_t   s_pending_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    summary_task_t* queue[SUMMARY_QUEUE_CAP];
    size_t          head;
    size_t          tail;
    size_t          count;
    pthread_mutex_t lock;
    pthread_cond_t  not_empty;
    bool            shutdown;
    bool            initialized;
    pthread_t       workers[2];
    bool            worker_started[2];
} summary_worker_pool_t;

static summary_worker_pool_t s_pool = {.lock = PTHREAD_MUTEX_INITIALIZER,
                                       .not_empty = PTHREAD_COND_INITIALIZER,
                                       .initialized = false,
                                       .shutdown = false};

typedef struct {
    int64_t session_id;
    int     in_flight;
} summary_inflight_t;

static summary_inflight_t s_inflight[SUMMARY_INFLIGHT_SLOTS];
static size_t             s_inflight_head = 0;
static pthread_mutex_t    s_inflight_lock = PTHREAD_MUTEX_INITIALIZER;

/* Get a slot: if the same session hits, mark found_existing; otherwise prefer scanning for a free slot. */
size_t
ai_summary_internal_inflight_acquire(int64_t session_id, int* found_existing)
{
    pthread_mutex_lock(&s_inflight_lock);
    *found_existing = 0;
    for (size_t i = 0; i < SUMMARY_INFLIGHT_SLOTS; i++) {
        if (s_inflight[i].in_flight && s_inflight[i].session_id == session_id) {
            pthread_mutex_unlock(&s_inflight_lock);
            *found_existing = 1;
            return i;
        }
    }
    for (size_t off = 0; off < SUMMARY_INFLIGHT_SLOTS; off++) {
        size_t idx = (s_inflight_head + off) % SUMMARY_INFLIGHT_SLOTS;
        if (!s_inflight[idx].in_flight) {
            s_inflight[idx].session_id = session_id;
            s_inflight[idx].in_flight = 1;
            s_inflight_head = (idx + 1) % SUMMARY_INFLIGHT_SLOTS;
            pthread_mutex_unlock(&s_inflight_lock);
            return idx;
        }
    }
    pthread_mutex_unlock(&s_inflight_lock);
    return SUMMARY_INFLIGHT_SLOTS;
}

void
ai_summary_internal_inflight_release(size_t idx)
{
    if (idx >= SUMMARY_INFLIGHT_SLOTS) {
        return;
    }
    pthread_mutex_lock(&s_inflight_lock);
    s_inflight[idx].in_flight = 0;
    s_inflight[idx].session_id = 0;
    pthread_mutex_unlock(&s_inflight_lock);
}

/* Worker thread: stage the generated summary. Does not touch the DB - the csilk single-connection SQLite pool shared
 * with the request thread cannot be safely read/written across threads, so persistence is handed back to the main thread (ai_summary_flush_pending). */
static void
summary_stage_result(int64_t     session_id,
                     int64_t     user_id,
                     const char* text,
                     int         completion_tokens,
                     bool        is_topic)
{
    if (!text || !text[0]) {
        return;
    }
    char* copy = strdup(text);
    if (!copy) {
        return;
    }
    pthread_mutex_lock(&s_pending_lock);
    size_t slot = SUMMARY_PENDING_SLOTS;
    for (size_t i = 0; i < SUMMARY_PENDING_SLOTS; i++) {
        if (s_pending[i].text && s_pending[i].session_id == session_id) {
            free(s_pending[i].text); /* Old staged result for the same session is overwritten by the new one */
            slot = i;
            break;
        }
    }
    if (slot == SUMMARY_PENDING_SLOTS) {
        for (size_t i = 0; i < SUMMARY_PENDING_SLOTS; i++) {
            if (!s_pending[i].text) {
                slot = i;
                break;
            }
        }
    }
    if (slot == SUMMARY_PENDING_SLOTS) {
        /* All slots full: LRU replaces the oldest item */
        size_t oldest = 0;
        time_t oldest_time = s_pending[0].created_at;
        for (size_t i = 1; i < SUMMARY_PENDING_SLOTS; i++) {
            if (s_pending[i].created_at < oldest_time) {
                oldest_time = s_pending[i].created_at;
                oldest = i;
            }
        }
        slot = oldest;
        free(s_pending[slot].text);
    }
    s_pending[slot].session_id = session_id;
    s_pending[slot].user_id = user_id;
    s_pending[slot].is_topic = is_topic;
    s_pending[slot].text = copy;
    s_pending[slot].completion_tokens = completion_tokens;
    s_pending[slot].created_at = time(NULL);
    pthread_mutex_unlock(&s_pending_lock);
}

static void
flush_staged_summary_entry(csilk_db_pool_t* pool,
                           int64_t          session_id,
                           int64_t          user_id,
                           char*            text,
                           int              tokens,
                           bool             is_topic)
{
    if (!text) {
        return;
    }
    mf_ai_summary_upsert(pool, session_id, user_id, text, tokens);
    if (user_id > 0) {
        csilk_json_t*       sess = mf_ai_session_get(pool, user_id, session_id);
        const csilk_json_t* s0 =
            (sess && csilk_json_is_array(sess) && csilk_json_array_size(sess) > 0)
                ? csilk_json_array_get(sess, 0)
                : sess;
        const char* stitle = s0 ? csilk_json_get_string(s0, "title") : NULL;
        csilk_json_t* sp = csilk_json_object();
        int64_t       pid = 1000000000000LL + session_id;
        csilk_json_add_int(sp, "point_id", pid);
        csilk_json_add_int(sp, "id", pid);
        csilk_json_add_int(sp, "user_id", user_id);
        csilk_json_add_int(sp, "session_id", session_id);
        csilk_json_add_string(sp, "doc_type", "session_summary");
        csilk_json_add_string(sp, "kind", "fact");
        csilk_json_add_string(sp, "status", "active");
        csilk_json_add_string(sp, "title", stitle ? stitle : "");
        csilk_json_add_string(sp, "content", text);
        size_t slen = 0;
        char*  pstr = csilk_json_serialize(sp, &slen);
        csilk_json_free(sp);
        if (sess) {
            csilk_json_free(sess);
        }
        if (pstr) {
            (void)mf_ai_memory_outbox_enqueue(pool, user_id, 0, "upsert", pstr);
            free(pstr);
            ai_memory_sync_kick(pool);
        }
        if (!is_topic) {
            (void)ai_memory_distill_enqueue_session(pool, user_id, session_id);
        }
    }
    free(text);
}

/* Main thread: serially persist the staged summary for a session (should be called before reading/triggering summaries). */
void
ai_summary_flush_pending(csilk_db_pool_t* pool, int64_t session_id)
{
    if (!pool || session_id <= 0) {
        return;
    }
    char*   text = NULL;
    int64_t user_id = 0;
    int     tokens = 0;
    bool    is_topic = false;
    pthread_mutex_lock(&s_pending_lock);
    for (size_t i = 0; i < SUMMARY_PENDING_SLOTS; i++) {
        if (s_pending[i].text && s_pending[i].session_id == session_id) {
            text = s_pending[i].text;
            user_id = s_pending[i].user_id;
            tokens = s_pending[i].completion_tokens;
            is_topic = s_pending[i].is_topic;
            s_pending[i].text = NULL;
            s_pending[i].session_id = 0;
            s_pending[i].is_topic = false;
            break;
        }
    }
    pthread_mutex_unlock(&s_pending_lock);
    flush_staged_summary_entry(pool, session_id, user_id, text, tokens, is_topic);
}

void
ai_summary_flush_all_pending(csilk_db_pool_t* pool)
{
    if (!pool) {
        return;
    }
    int64_t sids[SUMMARY_PENDING_SLOTS] = {0};
    int64_t uids[SUMMARY_PENDING_SLOTS] = {0};
    char*   texts[SUMMARY_PENDING_SLOTS] = {0};
    int     tokens[SUMMARY_PENDING_SLOTS] = {0};
    bool    topics[SUMMARY_PENDING_SLOTS] = {0};
    size_t  cnt = 0;

    pthread_mutex_lock(&s_pending_lock);
    for (size_t i = 0; i < SUMMARY_PENDING_SLOTS; i++) {
        if (s_pending[i].text) {
            sids[cnt] = s_pending[i].session_id;
            uids[cnt] = s_pending[i].user_id;
            texts[cnt] = s_pending[i].text;
            tokens[cnt] = s_pending[i].completion_tokens;
            topics[cnt] = s_pending[i].is_topic;
            s_pending[i].text = NULL;
            s_pending[i].session_id = 0;
            s_pending[i].is_topic = false;
            cnt++;
        }
    }
    pthread_mutex_unlock(&s_pending_lock);

    for (size_t i = 0; i < cnt; i++) {
        flush_staged_summary_entry(
            pool, sids[i], uids[i], texts[i], tokens[i], topics[i]);
    }
}

void
ai_summary_internal_task_destroy(summary_task_t* task)
{
    if (!task) {
        return;
    }
    explicit_bzero(task->api_key, sizeof(task->api_key));
    free(task->user_prompt);
    free(task);
}

static void
summary_worker(summary_task_t* task)
{
    /* Worker never touches the DB: history reading and prompt construction were done by the triggering thread
       (task->user_prompt); results are staged via summary_stage_result and persisted by the main thread. */
    csilk_ai_t* inst =
        csilk_ai_new(task->dname, task->api_key, task->base_url[0] ? task->base_url : NULL);
    explicit_bzero(task->api_key, sizeof(task->api_key));
    if (!inst) {
        ai_summary_internal_inflight_release(task->inflight_idx);
        ai_summary_internal_task_destroy(task);
        return;
    }

    csilk_ai_message_t messages[2] = {
        {.role = "system", .content = "You are a conversation summarization assistant, responsible for condensing long conversations into concise summaries."},
        {.role = "user",   .content = task->user_prompt                               },
    };
    int max_out = task->is_topic ? SUMMARY_TOPIC_MAX_OUTPUT_TOKENS : SUMMARY_MAX_OUTPUT_TOKENS;
    csilk_ai_chat_request_t req = {
        .model = task->model,
        .messages = messages,
        .message_count = 2,
        .temperature = 0.2,
        .max_tokens = max_out,
        .stream = 0,
        .timeout_ms = task->is_topic ? 60000 : 120000,
    };
    csilk_ai_chat_response_t res = {0};
    int                      rc = csilk_ai_chat(inst, &req, &res);

    if (rc == 0 && res.content && res.content[0]) {
        /* Do not touch the DB here (shares csilk single connection with the request thread): stage the result for main-thread persistence */
        summary_stage_result(task->session_id,
                             task->user_id,
                             res.content,
                             res.completion_tokens,
                             task->is_topic);
    } else if (res.error_message && res.error_message[0]) {
        fprintf(stderr,
                "[ai-summary] session=%ld summary failed: %s\n",
                (long)task->session_id,
                res.error_message);
    }

    csilk_ai_chat_response_free(&res);
    csilk_ai_free(inst);
    free(task->user_prompt);
    /* Release the in-flight slot before destroying the task */
    ai_summary_internal_inflight_release(task->inflight_idx);
    free(task);
}

static void*
summary_pool_worker_entry(void* arg)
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
        summary_task_t* task = s_pool.queue[s_pool.head];
        s_pool.head = (s_pool.head + 1) % SUMMARY_QUEUE_CAP;
        s_pool.count--;
        pthread_mutex_unlock(&s_pool.lock);

        summary_worker(task);
    }
    return NULL;
}

void
ai_summary_pool_init(void)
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
    s_pool.worker_started[0] =
        (pthread_create(&s_pool.workers[0], NULL, summary_pool_worker_entry, NULL) == 0);
    s_pool.worker_started[1] =
        (pthread_create(&s_pool.workers[1], NULL, summary_pool_worker_entry, NULL) == 0);
    if (!s_pool.worker_started[0] && !s_pool.worker_started[1]) {
        s_pool.initialized = false;
        pthread_mutex_unlock(&s_pool.lock);
        return;
    }
    s_pool.initialized = true;
    pthread_mutex_unlock(&s_pool.lock);
}

void
ai_summary_pool_shutdown(void)
{
    pthread_mutex_lock(&s_pool.lock);
    if (!s_pool.initialized) {
        pthread_mutex_unlock(&s_pool.lock);
        return;
    }
    s_pool.shutdown = true;
    bool join0 = s_pool.worker_started[0];
    bool join1 = s_pool.worker_started[1];
    s_pool.worker_started[0] = false;
    s_pool.worker_started[1] = false;
    pthread_cond_broadcast(&s_pool.not_empty);
    pthread_mutex_unlock(&s_pool.lock);

    if (join0) {
        pthread_join(s_pool.workers[0], NULL);
    }
    if (join1) {
        pthread_join(s_pool.workers[1], NULL);
    }

    pthread_mutex_lock(&s_pool.lock);
    /* Clear tasks in the task queue */
    while (s_pool.count > 0) {
        summary_task_t* task = s_pool.queue[s_pool.head];
        s_pool.head = (s_pool.head + 1) % SUMMARY_QUEUE_CAP;
        s_pool.count--;
        if (task) {
            ai_summary_internal_inflight_release(task->inflight_idx);
            ai_summary_internal_task_destroy(task);
        }
    }
    s_pool.initialized = false;
    pthread_mutex_unlock(&s_pool.lock);

    /* Clear unpersisted text in pending staging slots and the throttle table */
    pthread_mutex_lock(&s_pending_lock);
    for (size_t i = 0; i < SUMMARY_PENDING_SLOTS; i++) {
        if (s_pending[i].text) {
            free(s_pending[i].text);
            s_pending[i].text = NULL;
        }
        s_pending[i].session_id = 0;
        s_pending[i].is_topic = false;
    }
    pthread_mutex_unlock(&s_pending_lock);
    ai_summary_internal_reset_topic_throttle();
}

bool
ai_summary_internal_pool_ready(void)
{
    pthread_mutex_lock(&s_pool.lock);
    bool ready = s_pool.initialized && !s_pool.shutdown;
    pthread_mutex_unlock(&s_pool.lock);
    return ready;
}

bool
ai_summary_internal_queue_push(summary_task_t* task)
{
    if (!task) {
        return false;
    }
    pthread_mutex_lock(&s_pool.lock);
    if (!s_pool.initialized || s_pool.shutdown || s_pool.count >= SUMMARY_QUEUE_CAP) {
        pthread_mutex_unlock(&s_pool.lock);
        return false;
    }
    s_pool.queue[s_pool.tail] = task;
    s_pool.tail = (s_pool.tail + 1) % SUMMARY_QUEUE_CAP;
    s_pool.count++;
    pthread_cond_signal(&s_pool.not_empty);
    pthread_mutex_unlock(&s_pool.lock);
    return true;
}

size_t
ai_summary_pool_queue_count(void)
{
    pthread_mutex_lock(&s_pool.lock);
    size_t c = s_pool.count;
    pthread_mutex_unlock(&s_pool.lock);
    return c;
}

size_t
ai_summary_pending_slots_count(void)
{
    pthread_mutex_lock(&s_pending_lock);
    size_t cnt = 0;
    for (size_t i = 0; i < SUMMARY_PENDING_SLOTS; i++) {
        if (s_pending[i].text) {
            cnt++;
        }
    }
    pthread_mutex_unlock(&s_pending_lock);
    return cnt;
}

int
ai_summary_pool_enqueue_test_task(int64_t session_id, int64_t user_id, const char* prompt)
{
    pthread_mutex_lock(&s_pool.lock);
    if (!s_pool.initialized || s_pool.shutdown) {
        pthread_mutex_unlock(&s_pool.lock);
        return -1;
    }
    if (s_pool.count >= SUMMARY_QUEUE_CAP) {
        pthread_mutex_unlock(&s_pool.lock);
        summary_stage_result(session_id, user_id, prompt, 10, false);
        return 0;
    }
    int    found = 0;
    size_t idx = ai_summary_internal_inflight_acquire(session_id, &found);

    summary_task_t* task = (summary_task_t*)calloc(1, sizeof(summary_task_t));
    if (!task) {
        ai_summary_internal_inflight_release(idx);
        pthread_mutex_unlock(&s_pool.lock);
        return -1;
    }
    task->user_id = user_id;
    task->session_id = session_id;
    task->inflight_idx = idx;
    task->user_prompt = strdup(prompt ? prompt : "");

    s_pool.queue[s_pool.tail] = task;
    s_pool.tail = (s_pool.tail + 1) % SUMMARY_QUEUE_CAP;
    s_pool.count++;
    pthread_cond_signal(&s_pool.not_empty);
    pthread_mutex_unlock(&s_pool.lock);

    summary_stage_result(session_id, user_id, prompt, 10, false);
    return 0;
}
