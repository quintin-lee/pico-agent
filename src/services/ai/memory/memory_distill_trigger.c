#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/memory_distill_internal.h"
#include "services/ai/memory/memory_distill_priv.h"
#include "application/ai/config_provider.h"
#include "common/ai_config.h"
#include "common/http_safety.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "services/ai/model/provider.h"
#include "services/ai/tools/mask.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>

#define DISTILL_THROTTLE_CAP 64

typedef struct {
    int64_t session_id;
    int64_t last_msg_count;
    time_t  last_ts;
} distill_throttle_t;

static distill_throttle_t s_throttle[DISTILL_THROTTLE_CAP];
static pthread_mutex_t    s_throttle_lock = PTHREAD_MUTEX_INITIALIZER;

int
ai_memory_distill_enqueue_session(csilk_db_pool_t* pool, int64_t user_id, int64_t session_id)
{
    if (!pool || user_id <= 0 || session_id <= 0) {
        return -1;
    }
    if (!memory_distill_priv_pool_ready()) {
        return 0;
    }
    if (!memory_distill_priv_inflight_acquire(session_id)) {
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
        memory_distill_priv_inflight_release(session_id);
        return 0;
    }

    memory_distill_task_t* t = (memory_distill_task_t*)calloc(1, sizeof(memory_distill_task_t));
    if (!t) {
        if (cfg) {
            ai_config_release(cfg);
        }
        memory_distill_priv_inflight_release(session_id);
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
        memory_distill_priv_inflight_release(session_id);
        memory_distill_priv_task_destroy(t);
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
        memory_distill_priv_inflight_release(session_id);
        memory_distill_priv_task_destroy(t);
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
        memory_distill_priv_inflight_release(session_id);
        memory_distill_priv_task_destroy(t);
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

    if (!memory_distill_priv_queue_push(t)) {
        memory_distill_priv_inflight_release(session_id);
        memory_distill_priv_task_destroy(t);
        return -1;
    }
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
    if (!memory_distill_priv_pool_ready()) {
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
