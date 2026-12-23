#include "services/ai/memory/summary_internal.h"
#include "services/ai/model/provider.h"
#include "services/ai/tools/mask.h"
#include "services/ai/ai_service.h"
#include "common/ai_config.h"
#include "common/db.h"
#include "common/http_safety.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    int64_t session_id;
    int64_t last_msg_count;
    time_t  last_ts;
} summary_topic_throttle_t;

static summary_topic_throttle_t s_topic_throttle[SUMMARY_TOPIC_THROTTLE_CAP];
static pthread_mutex_t          s_topic_throttle_lock = PTHREAD_MUTEX_INITIALIZER;

void
ai_summary_internal_reset_topic_throttle(void)
{
    pthread_mutex_lock(&s_topic_throttle_lock);
    memset(s_topic_throttle, 0, sizeof(s_topic_throttle));
    pthread_mutex_unlock(&s_topic_throttle_lock);
}

/* Join a csilk_json_t message array into "role: content\n" lines for the summarization LLM to read. */
static char*
build_history_transcript(const csilk_json_t* msgs)
{
    if (!msgs) {
        return NULL;
    }
    size_t count = csilk_json_array_size(msgs);
    if (count == 0) {
        return NULL;
    }
    size_t total = 0;
    for (size_t i = 0; i < count; i++) {
        csilk_json_t* item = csilk_json_array_get(msgs, i);
        if (!item) {
            continue;
        }
        const char* role = csilk_json_get_string(item, "role");
        const char* content = csilk_json_get_string(item, "content");
        total += (role ? strlen(role) : 1) + 2 + (content ? strlen(content) : 0) + 1;
    }
    if (total == 0) {
        return NULL;
    }
    char* buf = (char*)malloc(total + 1);
    if (!buf) {
        return NULL;
    }
    size_t off = 0;
    for (size_t i = 0; i < count; i++) {
        csilk_json_t* item = csilk_json_array_get(msgs, i);
        if (!item) {
            continue;
        }
        const char* role = csilk_json_get_string(item, "role");
        const char* content = csilk_json_get_string(item, "content");
        off += (size_t)snprintf(
            buf + off, total + 1 - off, "%s: %s\n", role ? role : "?", content ? content : "");
    }
    buf[off] = '\0';
    return buf;
}

static bool
enqueue_summary_task(csilk_db_pool_t* pool, ai_runtime_context_t* ctx, bool is_topic)
{
    ai_config_t*   cfg = ai_config_acquire();
    ai_provider_t* prov = NULL;
    if (cfg) {
        prov = ai_config_find_provider(cfg, ctx->provider_id[0] ? ctx->provider_id : NULL);
        if (!prov) {
            prov = ai_config_default_provider(cfg);
        }
    }
    const char* req_pm =
        ctx->metadata ? csilk_json_get_string(ctx->metadata, "privacy_mode") : NULL;
    ai_privacy_mode_t effective_mode =
        ai_privacy_mode_effective(ai_privacy_mode_from_env(),
                                  ai_privacy_mode_parse(cfg ? cfg->privacy_mode : NULL),
                                  ai_privacy_mode_parse(req_pm));
    bool block_cloud_summary =
        (effective_mode == AI_PRIVACY_RATIO_ONLY && !ai_provider_is_local_ollama(prov));
    if (block_cloud_summary) {
        ai_config_release(cfg);
        return false;
    }

    /* Copy the needed provider fields to the stack up front and release the cfg reference immediately,
     * to prevent early-return paths from leaking ai_config_release(cfg) and thus the config object and API key */
    char prov_dname[32] = {0};
    char prov_api_key[512] = {0};
    char prov_base_url[512] = {0};
    char prov_first_model[128] = {0};
    bool prov_ready = false;
    if (prov) {
        const char* dname = ai_provider_resolve_driver(prov);
        bool        is_ollama = (strcmp(dname, "ollama") == 0);
        bool        has_resolved =
            (ai_provider_resolve_api_key(prov, prov_api_key, sizeof(prov_api_key)) == 0);
        bool url_ok = true;
        if (prov->base_url[0]) {
            url_ok = (mf_http_validate_and_resolve_url(prov->base_url,
                                                       512,
                                                       ai_provider_allow_local(dname),
                                                       mf_http_env_has_proxy(),
                                                       NULL,
                                                       0) == 0);
        }
        if ((has_resolved || is_ollama) && url_ok) {
            prov_ready = true;
            snprintf(prov_dname, sizeof(prov_dname), "%s", dname);
            snprintf(prov_base_url,
                     sizeof(prov_base_url),
                     "%s",
                     prov->base_url[0] ? prov->base_url : "");
            if (prov->models && prov->model_count > 0 && prov->models[0] && prov->models[0][0]) {
                snprintf(prov_first_model, sizeof(prov_first_model), "%s", prov->models[0]);
            }
        }
    }
    ai_config_release(cfg);

    int    found = 0;
    size_t idx = ai_summary_internal_inflight_acquire(ctx->session_id, &found);
    if (found) {
        explicit_bzero(prov_api_key, sizeof(prov_api_key));
        return false;
    }

    csilk_json_t* hist =
        mf_ai_message_recent(pool, ctx->session_id, is_topic ? 16 : SUMMARY_HISTORY_LIMIT);
    char* prev = is_topic ? NULL : mf_ai_summary_get(pool, ctx->session_id);
    char* transcript = build_history_transcript(hist);
    if (hist) {
        csilk_json_free(hist);
    }
    if (!transcript) {
        free(prev);
        explicit_bzero(prov_api_key, sizeof(prov_api_key));
        ai_summary_internal_inflight_release(idx);
        return false;
    }
    ai_mask_pii_text(transcript, transcript, strlen(transcript) + 1);
    if (prev && prev[0]) {
        ai_mask_pii_text(prev, prev, strlen(prev) + 1);
    }
    size_t prompt_cap = strlen(transcript) + (prev && prev[0] ? strlen(prev) : 0) + 512;
    char*  user_prompt = (char*)malloc(prompt_cap);
    if (user_prompt) {
        if (is_topic) {
            snprintf(user_prompt,
                     prompt_cap,
                     "Here is the conversation transcript:\n%s\n\n"
                     "Please generate a concise topic summary in 1~2 sentences (no more than 120 characters), covering the discussion topic,"
                     "key conclusions and decision points, for later retrieval of past sessions.",
                     transcript);
        } else if (prev && prev[0]) {
            snprintf(user_prompt,
                     prompt_cap,
                     "Here is the previous conversation summary:\n%s\n\nHere is the latest conversation transcript:\n%s\n\n"
                     "Please synthesize the above into a concise, coherent overall conversation summary,"
                     "preserving key facts, user preferences and decision points, no more than 500 characters.",
                     prev,
                     transcript);
        } else {
            snprintf(user_prompt,
                     prompt_cap,
                     "Here is the conversation transcript:\n%s\n\n"
                     "Please generate a concise, coherent conversation summary preserving key facts, user preferences and decision points, no more than "
                     "500 characters.",
                     transcript);
        }
    }
    free(transcript);
    free(prev);
    if (!user_prompt) {
        explicit_bzero(prov_api_key, sizeof(prov_api_key));
        ai_summary_internal_inflight_release(idx);
        return false;
    }

    summary_task_t* task = (summary_task_t*)calloc(1, sizeof(summary_task_t));
    if (!task) {
        free(user_prompt);
        explicit_bzero(prov_api_key, sizeof(prov_api_key));
        ai_summary_internal_inflight_release(idx);
        return false;
    }
    task->user_id = ctx->user_id;
    task->session_id = ctx->session_id;
    task->is_topic = is_topic;
    task->inflight_idx = idx;
    task->user_prompt = user_prompt;

    if (prov_ready) {
        task->has_key = 1;
        snprintf(task->dname, sizeof(task->dname), "%s", prov_dname);
        snprintf(task->api_key, sizeof(task->api_key), "%s", prov_api_key);
        snprintf(task->base_url, sizeof(task->base_url), "%s", prov_base_url);
        snprintf(task->model,
                 sizeof(task->model),
                 "%s",
                 ctx->model_name[0]
                     ? ctx->model_name
                     : (prov_first_model[0] ? prov_first_model : "gpt-4o-mini"));
    }
    explicit_bzero(prov_api_key, sizeof(prov_api_key));
    if (!task->has_key || !ai_summary_internal_queue_push(task)) {
        ai_summary_internal_task_destroy(task);
        ai_summary_internal_inflight_release(idx);
        return false;
    }
    return true;
}

void
ai_summary_maybe_trigger(csilk_db_pool_t* pool, ai_runtime_context_t* ctx)
{
    if (!pool || !ctx || ctx->session_id <= 0 || ctx->limits.token_budget <= 0) {
        return;
    }
    ai_summary_flush_pending(pool, ctx->session_id);
    if (ctx->stats.total_tokens < (int)(ctx->limits.token_budget * SUMMARY_TRIGGER_RATIO)) {
        return;
    }
    (void)enqueue_summary_task(pool, ctx, false);
}

void
ai_summary_maybe_trigger_topic(csilk_db_pool_t* pool, ai_runtime_context_t* ctx)
{
    if (!pool || !ctx || ctx->session_id <= 0 || ctx->user_id <= 0 ||
        !ai_summary_internal_pool_ready()) {
        return;
    }
    ai_summary_flush_pending(pool, ctx->session_id);

    int64_t       total_msgs = 0;
    csilk_json_t* first_page = mf_ai_message_list(pool, ctx->session_id, 1, 1, &total_msgs);
    if (first_page) {
        csilk_json_free(first_page);
    }
    if (total_msgs < SUMMARY_TOPIC_MIN_MESSAGES) {
        return;
    }

    time_t  now = time(NULL);
    ssize_t slot = -1;
    ssize_t free_slot = -1;
    ssize_t oldest_slot = 0;
    pthread_mutex_lock(&s_topic_throttle_lock);
    for (size_t i = 0; i < SUMMARY_TOPIC_THROTTLE_CAP; i++) {
        if (s_topic_throttle[i].session_id == ctx->session_id) {
            slot = (ssize_t)i;
            break;
        }
        if (s_topic_throttle[i].session_id == 0 && free_slot < 0) {
            free_slot = (ssize_t)i;
        }
        if (s_topic_throttle[i].last_ts < s_topic_throttle[oldest_slot].last_ts) {
            oldest_slot = (ssize_t)i;
        }
    }
    if (slot >= 0) {
        bool enough_new = (total_msgs - s_topic_throttle[slot].last_msg_count) >= 8;
        bool enough_time = (now - s_topic_throttle[slot].last_ts) >= SUMMARY_TOPIC_COOLDOWN_SEC;
        if (!enough_new || !enough_time) {
            pthread_mutex_unlock(&s_topic_throttle_lock);
            return;
        }
    }
    pthread_mutex_unlock(&s_topic_throttle_lock);

    if (slot < 0 && total_msgs < 16) {
        char* existing = mf_ai_summary_get(pool, ctx->session_id);
        bool  has_existing = (existing && existing[0] != '\0');
        free(existing);
        if (has_existing) {
            return;
        }
    }

    if (enqueue_summary_task(pool, ctx, true)) {
        pthread_mutex_lock(&s_topic_throttle_lock);
        ssize_t target = (slot >= 0) ? slot : ((free_slot >= 0) ? free_slot : oldest_slot);
        s_topic_throttle[target].session_id = ctx->session_id;
        s_topic_throttle[target].last_msg_count = total_msgs;
        s_topic_throttle[target].last_ts = now;
        pthread_mutex_unlock(&s_topic_throttle_lock);
    }
}
