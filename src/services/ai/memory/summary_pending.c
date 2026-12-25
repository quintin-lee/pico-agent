#include "services/ai/memory/summary_internal.h"
#include "services/ai/memory/summary_priv.h"
#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/memory_sync.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

/* Worker thread: stage the generated summary. Does not touch the DB - the csilk single-connection SQLite pool shared
 * with the request thread cannot be safely read/written across threads, so persistence is handed back to the main thread (ai_summary_flush_pending). */
void
ai_summary_priv_stage_result(int64_t     session_id,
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
ai_summary_priv_clear_pending(void)
{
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
