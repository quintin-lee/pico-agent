/**
 * @file cloud_automation_scheduler.c
 * @brief Ticker thread + run executor for server-side cloud automations.
 *
 * Threading model: one dedicated ticker thread (started by server bootstrap)
 * polls due definitions every CLOUD_AUTOMATION_TICK_MS and submits each run
 * through the persistent async task manager (mf_async_task_submit), which
 * provides worker pooling, dedupe, and fail_stale recovery after restarts.
 * The run body uses the headless ai_runtime_execute() path (no HTTP context),
 * creating a normal chat session so every client syncs the result.
 */
#include "application/automation/cloud_automation_scheduler.h"

#include "application/ai/config_provider.h"
#include "application/automation/cloud_automation_events.h"
#include "application/task/async_task_manager.h"
#include "common/schedule_cron.h"
#include "domain/ai/rules.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "infrastructure/repositories/cloud_automation_repo_impl.h"
#include "services/ai/runtime/loop.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CLOUD_AUTOMATION_TICK_MS 5000
#define CLOUD_AUTOMATION_BATCH 4

static pthread_t          g_tick_thread;
static pthread_mutex_t    g_tick_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t     g_tick_cond = PTHREAD_COND_INITIALIZER;
static volatile bool      g_running = false;
static csilk_db_pool_t*   g_pool = NULL;

static int64_t
now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

bool
cloud_automation_scheduler_enabled(void)
{
    const char* env = getenv("PICO_AGENT_CLOUD_AUTOMATIONS");
    /* Default on; only an explicit "0" disables it. */
    return !(env && env[0] && strcmp(env, "0") == 0);
}

/* -------------------------------------------------------------------------- */
/* Run executor                                                                  */
/* -------------------------------------------------------------------------- */

typedef struct {
    char     automation_id[64];
    int64_t  user_id;
    char     prompt[4096];
    char     provider_id[64];
    char     model[128];
} cloud_run_arg_t;

/* Field scratch caps for borrowed-JSON-to-arg copies (match cloud_run_arg_t). */
#define CLOUD_RUN_FIELD_PROMPT_MAX   sizeof(((cloud_run_arg_t*)0)->prompt)
#define CLOUD_RUN_FIELD_MODEL_MAX    sizeof(((cloud_run_arg_t*)0)->model)
#define CLOUD_RUN_FIELD_PROVIDER_MAX sizeof(((cloud_run_arg_t*)0)->provider_id)

/* Bounded copy of a borrowed JSON string; NULL-safe. */
static void
cloud_field_copy(char* dst, size_t cap, const char* src)
{
    if (!dst || cap == 0) {
        return;
    }
    snprintf(dst, cap, "%s", src ? src : "");
}

static void
cloud_run_arg_free(void* raw)
{
    free(raw);
}

/**
 * Publish a run lifecycle event on the process-local bus. Failures are silent:
 * the bus is best-effort and clients also poll /runs for history.
 */
static void
publish_run_event(int64_t user_id,
                  const char* automation_id,
                  const char* topic,
                  int64_t session_id,
                  const char* error,
                  int64_t started_ms,
                  int64_t finished_ms)
{
    csilk_json_t* j = csilk_json_object();
    csilk_json_add_string(j, "automation_id", automation_id ? automation_id : "");
    if (session_id > 0) {
        csilk_json_add_number(j, "session_id", (double)session_id);
    } else {
        csilk_json_add_null(j, "session_id");
    }
    if (error && error[0]) {
        csilk_json_add_string(j, "error", error);
    }
    csilk_json_add_number(j, "started_at", (double)started_ms);
    if (finished_ms > 0) {
        csilk_json_add_number(j, "finished_at", (double)finished_ms);
    }
    char* s = csilk_json_serialize(j, NULL);
    cloud_automation_events_publish(user_id, topic, s ? s : "{}");
    free(s);
    csilk_json_free(j);
}

/**
 * Execute one automation run headlessly: create a titled chat session, persist
 * the user message, run the unified AI runtime synchronously (assistant reply
 * is persisted by the runtime when session_id > 0), and record the run row.
 */
static int
cloud_automation_run_task(csilk_db_pool_t* pool,
                          int64_t          task_id,
                          int64_t          user_id,
                          void*            arg,
                          char**           out_result_json,
                          char*            err_buf,
                          size_t           err_cap)
{
    (void)task_id;
    (void)user_id; /* the run payload carries the authoritative user_id */
    cloud_run_arg_t* a = (cloud_run_arg_t*)arg;
    if (!pool || !a || a->user_id <= 0) {
        snprintf(err_buf, err_cap, "Invalid automation run payload");
        return -1;
    }
    int64_t started = now_ms();

    /* 1. Create a normal chat session so every client syncs the result. */
    char title[160];
    snprintf(title, sizeof(title), "Automation: %s", a->automation_id);
    char title_norm[128];
    char title_err[256] = {0};
    if (mf_ai_rule_validate_session_title(title, title_norm, sizeof(title_norm),
                                          title_err, sizeof(title_err)) != 0) {
        snprintf(title_norm, sizeof(title_norm), "Automation");
    }
    int64_t sid = mf_ai_session_insert(pool,
                                       a->user_id,
                                       title_norm,
                                       a->model[0] ? a->model : NULL,
                                       a->provider_id[0] ? a->provider_id : NULL);
    if (sid <= 0) {
        snprintf(err_buf, err_cap, "Failed to create automation session");
        cloud_automation_run_repo_insert(pool, a->automation_id, a->user_id, 0, "failed",
                                         err_buf, started, now_ms());
        publish_run_event(a->user_id, a->automation_id, "run/failed", 0, err_buf, started, now_ms());
        return -1;
    }

    /* 2. Persist the user prompt. */
    mf_ai_message_insert(pool, sid, "user", a->prompt, a->model, NULL, NULL);
    publish_run_event(a->user_id, a->automation_id, "run/started", sid, NULL, started, 0);

    /* 3. Headless runtime execution (assistant reply persisted by runtime). */
    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    rctx.user_id = a->user_id;
    rctx.session_id = sid;
    if (a->provider_id[0]) {
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "%s", a->provider_id);
    }
    if (a->model[0]) {
        snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", a->model);
    }
    /* Cloud automations must not expose host coding tools (AGENTS.md §2). */
    rctx.enable_coding_tools = false;
    rctx.disable_tools = true;

    ai_config_t* cfg = ai_config_acquire();
    if (cfg && !rctx.provider_id[0] && cfg->default_model[0] && !rctx.model_name[0]) {
        snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", cfg->default_model);
    }
    csilk_json_t* history = mf_ai_message_recent(pool, sid, cfg ? cfg->context_size : 20);
    csilk_json_free(rctx.messages);
    rctx.messages = ai_context_build_messages(cfg, history, a->prompt);
    if (history) {
        csilk_json_free(history);
    }
    if (cfg) {
        ai_config_release(cfg);
    }

    ai_runtime_result_t res = ai_runtime_execute(pool, &rctx, NULL);
    bool ok = (res.status.code == AI_RUNTIME_ERR_OK);
    ai_runtime_context_free(&rctx);

    /* 4. Record the run outcome. */
    if (ok) {
        cloud_automation_run_repo_insert(pool, a->automation_id, a->user_id, sid, "done",
                                         NULL, started, now_ms());
        publish_run_event(a->user_id, a->automation_id, "run/finished", sid, NULL, started, now_ms());
        if (out_result_json) {
            csilk_json_t* j = csilk_json_object();
            csilk_json_add_number(j, "session_id", (double)sid);
            *out_result_json = csilk_json_serialize(j, NULL);
            csilk_json_free(j);
        }
        return 0;
    }
    snprintf(err_buf, err_cap, "Runtime error %d", (int)res.status.code);
    cloud_automation_run_repo_insert(pool, a->automation_id, a->user_id, sid, "failed",
                                     err_buf, started, now_ms());
    publish_run_event(a->user_id, a->automation_id, "run/failed", sid, err_buf, started, now_ms());
    return -1;
}

/* -------------------------------------------------------------------------- */
/* Scheduling                                                                    */
/* -------------------------------------------------------------------------- */

static int64_t
compute_next(const char* kind, const char* expr, const char* tz, int64_t after_ms)
{
    bool ok = false;
    int64_t next = pico_schedule_next_after(kind, expr, tz, after_ms, &ok);
    return ok ? next : 0;
}

static void
tick_once(void)
{
    csilk_db_pool_t* pool = g_pool;
    if (!pool) {
        return;
    }
    int64_t now = now_ms();
    for (int i = 0; i < CLOUD_AUTOMATION_BATCH; i++) {
        csilk_json_t* row = cloud_automation_repo_claim_one(pool, now);
        if (!row) {
            break;
        }
        const char* id = csilk_json_get_string(row, "id");
        const char* kind = csilk_json_get_string(row, "schedule_kind");
        const char* expr = csilk_json_get_string(row, "schedule_expr");
        const char* tz = csilk_json_get_string(row, "tz");
        int64_t user_id = db_get_int(row, "user_id");
        const char* prompt = csilk_json_get_string(row, "prompt");
        const char* model = csilk_json_get_string(row, "model");
        const char* provider = csilk_json_get_string(row, "provider");

        int64_t next = (kind && expr) ? compute_next(kind, expr, tz, now) : 0;
        if (next > 0) {
            cloud_automation_repo_set_next_run(pool, id, next);
        } else {
            /* Invalid schedule: disable to avoid a hot loop. */
            cloud_automation_repo_set_enabled(pool, user_id, id, false);
        }

        cloud_run_arg_t* arg = calloc(1, sizeof(*arg));
        if (!arg) {
            csilk_json_free(row);
            break;
        }
        snprintf(arg->automation_id, sizeof(arg->automation_id), "%s", id ? id : "");
        arg->user_id = user_id;
        snprintf(arg->prompt, sizeof(arg->prompt), "%s", prompt ? prompt : "");
        if (model) {
            snprintf(arg->model, sizeof(arg->model), "%s", model);
        }
        if (provider) {
            snprintf(arg->provider_id, sizeof(arg->provider_id), "%s", provider);
        }
        /* Dedupe on the fired slot (the due next_run_at captured before the
         * claim), so a retry of the same fire collapses while the next slot
         * still proceeds. */
        int64_t fired_slot = (int64_t)db_get_int(row, "fired_slot");
        if (fired_slot <= 0) {
            fired_slot = now;
        }
        char dedupe[96];
        snprintf(dedupe,
                 sizeof(dedupe),
                 "cloud-automation:%s:%lld",
                 id ? id : "",
                 (long long)fired_slot);
        mf_async_task_submit(pool,
                             user_id,
                             "cloud_automation",
                             dedupe,
                             "Cloud automation run",
                             cloud_automation_run_task,
                             arg,
                             cloud_run_arg_free,
                             NULL);
        csilk_json_free(row);
    }
}

static void*
tick_thread_main(void* unused)
{
    (void)unused;
    while (g_running) {
        tick_once();
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += (CLOUD_AUTOMATION_TICK_MS % 1000) * 1000000;
        deadline.tv_sec += CLOUD_AUTOMATION_TICK_MS / 1000 + deadline.tv_nsec / 1000000000;
        deadline.tv_nsec %= 1000000000;
        pthread_mutex_lock(&g_tick_lock);
        pthread_cond_timedwait(&g_tick_cond, &g_tick_lock, &deadline);
        pthread_mutex_unlock(&g_tick_lock);
    }
    return NULL;
}

int
cloud_automation_scheduler_start(csilk_db_pool_t* pool)
{
    if (!cloud_automation_scheduler_enabled()) {
        return 0;
    }
    if (!pool) {
        return -1;
    }
    pthread_mutex_lock(&g_tick_lock);
    if (g_running) {
        pthread_mutex_unlock(&g_tick_lock);
        return 0;
    }
    g_pool = pool;
    g_running = true;
    if (pthread_create(&g_tick_thread, NULL, tick_thread_main, NULL) != 0) {
        g_running = false;
        g_pool = NULL;
        pthread_mutex_unlock(&g_tick_lock);
        return -1;
    }
    pthread_mutex_unlock(&g_tick_lock);
    return 0;
}

void
cloud_automation_scheduler_stop(void)
{
    pthread_mutex_lock(&g_tick_lock);
    if (!g_running) {
        pthread_mutex_unlock(&g_tick_lock);
        return;
    }
    g_running = false;
    pthread_cond_broadcast(&g_tick_cond);
    pthread_mutex_unlock(&g_tick_lock);
    pthread_join(g_tick_thread, NULL);
    g_pool = NULL;
}

int
cloud_automation_scheduler_run_now(csilk_db_pool_t* pool, int64_t user_id, const char* id)
{
    if (!pool || user_id <= 0 || !id || !id[0]) {
        return -1;
    }
    csilk_json_t* def = cloud_automation_repo_get(pool, user_id, id);
    if (!def) {
        return -1;
    }
    /* Copy the fields BEFORE freeing the document: csilk_json_get_string
     * returns borrowed pointers into the JSON string pool, and using them
     * after csilk_json_free is a heap-use-after-free (ASan-confirmed on the
     * POST /:id/run path). */
    char prompt_buf[CLOUD_RUN_FIELD_PROMPT_MAX] = {0};
    char model_buf[CLOUD_RUN_FIELD_MODEL_MAX] = {0};
    char provider_buf[CLOUD_RUN_FIELD_PROVIDER_MAX] = {0};
    const char* prompt = csilk_json_get_string(def, "prompt");
    const char* model = csilk_json_get_string(def, "model");
    const char* provider = csilk_json_get_string(def, "provider");
    cloud_field_copy(prompt_buf, sizeof(prompt_buf), prompt);
    cloud_field_copy(model_buf, sizeof(model_buf), model);
    cloud_field_copy(provider_buf, sizeof(provider_buf), provider);
    csilk_json_free(def);

    cloud_run_arg_t* arg = calloc(1, sizeof(*arg));
    if (!arg) {
        return -1;
    }
    snprintf(arg->automation_id, sizeof(arg->automation_id), "%s", id);
    arg->user_id = user_id;
    cloud_field_copy(arg->prompt, sizeof(arg->prompt), prompt_buf);
    if (model_buf[0]) {
        cloud_field_copy(arg->model, sizeof(arg->model), model_buf);
    }
    if (provider_buf[0]) {
        cloud_field_copy(arg->provider_id, sizeof(arg->provider_id), provider_buf);
    }
    char dedupe[96];
    snprintf(dedupe, sizeof(dedupe), "cloud-automation-manual:%s:%lld", id, (long long)now_ms());
    int64_t task = mf_async_task_submit(pool,
                                        user_id,
                                        "cloud_automation",
                                        dedupe,
                                        "Cloud automation manual run",
                                        cloud_automation_run_task,
                                        arg,
                                        cloud_run_arg_free,
                                        NULL);
    return task > 0 ? 0 : -1;
}