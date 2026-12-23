#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/memory_distill_internal.h"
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
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DISTILL_QUEUE_CAP 32
#define DISTILL_PENDING_CAP 32
#define DISTILL_INFLIGHT_CAP 64
#define DISTILL_THROTTLE_CAP 64

typedef struct {
    int64_t user_id;
    int64_t session_id;
    char    dname[16];
    char    api_key[512];
    char    base_url[512];
    char    model[128];
    char*   user_prompt;
} distill_task_t;

typedef struct {
    bool          used;
    int64_t       user_id;
    int64_t       session_id;
    csilk_json_t* items; /* array */
} distill_pending_t;

typedef struct {
    distill_task_t* queue[DISTILL_QUEUE_CAP];
    size_t          head;
    size_t          tail;
    size_t          count;
    pthread_mutex_t lock;
    pthread_cond_t  not_empty;
    bool            shutdown;
    bool            initialized;
    pthread_t       worker;
    bool            worker_started;
} distill_pool_t;

static distill_pool_t    s_pool = {.lock = PTHREAD_MUTEX_INITIALIZER,
                                   .not_empty = PTHREAD_COND_INITIALIZER};
static distill_pending_t s_pending[DISTILL_PENDING_CAP];
static pthread_mutex_t   s_pending_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t           s_inflight[DISTILL_INFLIGHT_CAP];
static pthread_mutex_t   s_inflight_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    int64_t session_id;
    int64_t last_msg_count;
    time_t  last_ts;
} distill_throttle_t;

static distill_throttle_t s_throttle[DISTILL_THROTTLE_CAP];
static pthread_mutex_t    s_throttle_lock = PTHREAD_MUTEX_INITIALIZER;

static bool
inflight_acquire(int64_t session_id)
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

static void
inflight_release(int64_t session_id)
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

static void
distill_task_destroy(distill_task_t* t)
{
    if (!t) {
        return;
    }
    explicit_bzero(t->api_key, sizeof(t->api_key));
    free(t->user_prompt);
    free(t);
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
run_distill_task(distill_task_t* t)
{
    csilk_ai_t* inst =
        csilk_ai_new(t->dname, t->api_key, t->base_url[0] ? t->base_url : NULL);
    explicit_bzero(t->api_key, sizeof(t->api_key));
    if (!inst) {
        inflight_release(t->session_id);
        distill_task_destroy(t);
        return;
    }
    csilk_ai_message_t msgs[2] = {
        {.role = "system",
         .content =
             "You are a general-purpose long-term memory distiller. Extract only stable, cross-session reusable user profile, preferences,"
             "rules or long-term facts from the conversation (never record casual chat or one-off tasks). Compare against [Existing long-term memories]:"
             "if completely duplicated, output nothing; if it revises or conflicts with an existing memory, output op:\"update\" or "
             "op:\"conflict\" and reuse its key; for brand-new content output op:\"create\". Output a pure JSON array of at most 3 "
             "entries with no extra explanation; output [] if nothing can be distilled. Fields: kind(profile|preference|rule|fact),"
             "op(create|update|conflict),memory_key(English slug),title,content(<=200 chars),"
             "confidence(0~1),evidence(<=60 chars one-sentence basis),expires_at(optional YYYY-MM-DD or empty string)."},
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
    inflight_release(t->session_id);
    distill_task_destroy(t);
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
        distill_task_t* t = s_pool.queue[s_pool.head];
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
        distill_task_t* t = s_pool.queue[s_pool.head];
        s_pool.head = (s_pool.head + 1) % DISTILL_QUEUE_CAP;
        s_pool.count--;
        if (t) {
            inflight_release(t->session_id);
            distill_task_destroy(t);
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

int
ai_memory_distill_enqueue_session(csilk_db_pool_t* pool, int64_t user_id, int64_t session_id)
{
    if (!pool || user_id <= 0 || session_id <= 0) {
        return -1;
    }
    pthread_mutex_lock(&s_pool.lock);
    bool ready = s_pool.initialized && !s_pool.shutdown;
    pthread_mutex_unlock(&s_pool.lock);
    if (!ready) {
        return 0;
    }
    if (!inflight_acquire(session_id)) {
        return 0;
    }

    ai_config_t*      cfg = ai_config_acquire();
    ai_provider_t*    prov = cfg ? ai_config_default_provider(cfg) : NULL;
    ai_privacy_mode_t pm = ai_privacy_mode_effective(
        ai_privacy_mode_from_env(),
        ai_privacy_mode_parse(cfg ? cfg->privacy_mode : NULL),
        AI_PRIVACY_FULL);
    if (!prov || (pm == AI_PRIVACY_RATIO_ONLY && !ai_provider_is_local_ollama(prov))) {
        if (cfg) {
            ai_config_release(cfg);
        }
        inflight_release(session_id);
        return 0;
    }

    distill_task_t* t = (distill_task_t*)calloc(1, sizeof(distill_task_t));
    if (!t) {
        if (cfg) {
            ai_config_release(cfg);
        }
        inflight_release(session_id);
        return -1;
    }
    t->user_id = user_id;
    t->session_id = session_id;

    const char* dname = ai_provider_resolve_driver(prov);
    bool        is_ollama = (strcmp(dname, "ollama") == 0);
    bool        has_key =
        (ai_provider_resolve_api_key(prov, t->api_key, sizeof(t->api_key)) == 0);
    bool url_ok = !prov->base_url[0] ||
                  (mf_http_validate_and_resolve_url(prov->base_url,
                                                    512,
                                                    ai_provider_allow_local(dname),
                                                    mf_http_env_has_proxy(),
                                                    NULL,
                                                    0) == 0);
    if ((!has_key && !is_ollama) || !url_ok) {
        ai_config_release(cfg);
        inflight_release(session_id);
        distill_task_destroy(t);
        return 0;
    }
    snprintf(t->dname, sizeof(t->dname), "%s", dname);
    snprintf(t->base_url, sizeof(t->base_url), "%s", prov->base_url[0] ? prov->base_url : "");
    snprintf(t->model,
             sizeof(t->model),
             "%s",
             cfg->default_model[0]
                 ? cfg->default_model
                 : ((prov->models && prov->model_count > 0 && prov->models[0]) ? prov->models[0]
                                                                                : "gpt-4o-mini"));
    ai_config_release(cfg);

    csilk_json_t* msgs = mf_ai_message_recent(pool, session_id, 20);
    if (!msgs || csilk_json_array_size(msgs) < 2) {
        if (msgs) {
            csilk_json_free(msgs);
        }
        inflight_release(session_id);
        distill_task_destroy(t);
        return 0;
    }

    csilk_json_t* active = mf_ai_memory_repo_list_ex(
        pool, user_id, false, false, NULL, "active", NULL);

    size_t cap = 12288;
    char*  prompt = (char*)malloc(cap);
    if (!prompt) {
        if (active) {
            csilk_json_free(active);
        }
        csilk_json_free(msgs);
        inflight_release(session_id);
        distill_task_destroy(t);
        return -1;
    }
    size_t off = 0;
    if (active && csilk_json_is_array(active) && csilk_json_array_size(active) > 0) {
        off += (size_t)snprintf(prompt + off, cap - off, "[Existing long-term memories]\n");
        size_t an = csilk_json_array_size(active);
        for (size_t i = 0; i < an && i < 25 && off + 256 < cap; i++) {
            const csilk_json_t* row = csilk_json_array_get(active, i);
            const char*         rk = row ? csilk_json_get_string(row, "memory_key") : NULL;
            const char*         rkind = row ? csilk_json_get_string(row, "kind") : NULL;
            const char*         rtitle = row ? csilk_json_get_string(row, "title") : NULL;
            const char*         rcnt = row ? csilk_json_get_string(row, "content") : NULL;
            if (!rk || !rcnt || !rcnt[0]) {
                continue;
            }
            char stitle[88], scontent[88];
            mf_memory_distill_utf8_copy_safe(stitle, sizeof(stitle), rtitle ? rtitle : "", 80);
            mf_memory_distill_utf8_copy_safe(scontent, sizeof(scontent), rcnt, 80);
            int w = snprintf(prompt + off,
                             cap - off,
                             "- key=%s kind=%s title=%s: %s\n",
                             rk,
                             rkind ? rkind : "fact",
                             stitle,
                             scontent);
            if (w > 0 && (size_t)w < cap - off) {
                off += (size_t)w;
            }
        }
        if (off + 32 < cap) {
            off += (size_t)snprintf(prompt + off, cap - off, "\n");
        }
    }
    if (active) {
        csilk_json_free(active);
    }

    if (off + 32 < cap) {
        off += (size_t)snprintf(prompt + off, cap - off, "Conversation transcript:\n");
    }
    for (size_t i = 0; i < csilk_json_array_size(msgs) && off + 64 < cap; i++) {
        const csilk_json_t* m = csilk_json_array_get(msgs, i);
        const char*         role = m ? csilk_json_get_string(m, "role") : NULL;
        const char*         cnt = m ? csilk_json_get_string(m, "content") : NULL;
        if (!role || !cnt || !cnt[0]) {
            continue;
        }
        char snippet[608];
        mf_memory_distill_utf8_copy_safe(snippet, sizeof(snippet), cnt, 600);
        int w = snprintf(prompt + off, cap - off, "%s: %s\n", role, snippet);
        if (w > 0 && (size_t)w < cap - off) {
            off += (size_t)w;
        }
    }
    csilk_json_free(msgs);
    ai_mask_pii_text(prompt, prompt, strlen(prompt) + 1);
    t->user_prompt = prompt;

    pthread_mutex_lock(&s_pool.lock);
    if (!s_pool.initialized || s_pool.shutdown || s_pool.count >= DISTILL_QUEUE_CAP) {
        pthread_mutex_unlock(&s_pool.lock);
        inflight_release(session_id);
        distill_task_destroy(t);
        return -1;
    }
    s_pool.queue[s_pool.tail] = t;
    s_pool.tail = (s_pool.tail + 1) % DISTILL_QUEUE_CAP;
    s_pool.count++;
    pthread_cond_signal(&s_pool.not_empty);
    pthread_mutex_unlock(&s_pool.lock);
    return 0;
}

static bool
has_memory_signal_in_recent(const csilk_json_t* msgs)
{
    static const char* const kSignals[] = {
        "from now on", "default", "always", "never", "prefer", "habit", "rule", "remember", "require",
        "agreed", "note", "forbid", "use", "language", "style", "environment", "project",
    };
    if (!msgs || !csilk_json_is_array(msgs)) {
        return false;
    }
    size_t n = csilk_json_array_size(msgs);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* m = csilk_json_array_get(msgs, i);
        const char*         role = m ? csilk_json_get_string(m, "role") : NULL;
        const char*         cnt = m ? csilk_json_get_string(m, "content") : NULL;
        if (!role || strcmp(role, "user") != 0 || !cnt || !cnt[0]) {
            continue;
        }
        for (size_t k = 0; k < sizeof(kSignals) / sizeof(kSignals[0]); k++) {
            if (strstr(cnt, kSignals[k]) != NULL) {
                return true;
            }
        }
    }
    return false;
}

void
ai_memory_distill_reset_throttle(void)
{
    pthread_mutex_lock(&s_throttle_lock);
    memset(s_throttle, 0, sizeof(s_throttle));
    pthread_mutex_unlock(&s_throttle_lock);
}

void
ai_memory_distill_stage_test_items(int64_t       user_id,
                                   int64_t       session_id,
                                   csilk_json_t* items)
{
    stage_distill_result(user_id, session_id, items);
}

static void
find_throttle_slot_locked(int64_t session_id,
                          ssize_t* out_slot,
                          ssize_t* out_free,
                          ssize_t* out_oldest)
{
    ssize_t slot = -1;
    ssize_t free_slot = -1;
    ssize_t oldest_slot = 0;
    for (size_t i = 0; i < DISTILL_THROTTLE_CAP; i++) {
        if (s_throttle[i].session_id == session_id) {
            slot = (ssize_t)i;
            break;
        }
        if (s_throttle[i].session_id == 0 && free_slot < 0) {
            free_slot = (ssize_t)i;
        }
        if (s_throttle[i].last_ts < s_throttle[oldest_slot].last_ts) {
            oldest_slot = (ssize_t)i;
        }
    }
    *out_slot = slot;
    *out_free = free_slot;
    *out_oldest = oldest_slot;
}

void
ai_memory_distill_maybe_trigger(csilk_db_pool_t* pool, int64_t user_id, int64_t session_id)
{
    if (!pool || user_id <= 0 || session_id <= 0) {
        return;
    }
    pthread_mutex_lock(&s_pool.lock);
    bool ready = s_pool.initialized && !s_pool.shutdown;
    pthread_mutex_unlock(&s_pool.lock);
    if (!ready) {
        return;
    }

    int64_t       total_msgs = 0;
    csilk_json_t* first_page = mf_ai_message_list(pool, session_id, 1, 1, &total_msgs);
    if (first_page) {
        csilk_json_free(first_page);
    }
    if (total_msgs < 4) {
        return;
    }

    time_t  now = time(NULL);
    ssize_t slot = -1, free_slot = -1, oldest_slot = 0;
    pthread_mutex_lock(&s_throttle_lock);
    find_throttle_slot_locked(session_id, &slot, &free_slot, &oldest_slot);
    if (slot >= 0) {
        bool enough_new = (total_msgs - s_throttle[slot].last_msg_count) >= 4;
        bool enough_time = (now - s_throttle[slot].last_ts) >= 120;
        if (!enough_new || !enough_time) {
            pthread_mutex_unlock(&s_throttle_lock);
            return;
        }
    }
    pthread_mutex_unlock(&s_throttle_lock);

    csilk_json_t* recent = mf_ai_message_recent(pool, session_id, 6);
    bool          signal = has_memory_signal_in_recent(recent);
    if (recent) {
        csilk_json_free(recent);
    }
    if (!signal) {
        return;
    }

    if (ai_memory_distill_enqueue_session(pool, user_id, session_id) == 0) {
        pthread_mutex_lock(&s_throttle_lock);
        find_throttle_slot_locked(session_id, &slot, &free_slot, &oldest_slot);
        ssize_t target = (slot >= 0) ? slot : ((free_slot >= 0) ? free_slot : oldest_slot);
        s_throttle[target].session_id = session_id;
        s_throttle[target].last_msg_count = total_msgs;
        s_throttle[target].last_ts = now;
        pthread_mutex_unlock(&s_throttle_lock);
    }
}
