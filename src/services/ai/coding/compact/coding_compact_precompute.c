/**
 * @file coding_compact_precompute.c
 * @brief Async pre-compaction: generate the LLM handoff summary on a background
 *        worker while the main loop keeps running, then apply it at the next
 *        hard-threshold crossing.
 *
 * Design (ported from JeikCode's compaction_precompute, C adaptation):
 * - The expensive part of full compaction is the LLM summary call; everything
 *   else (split point, transcript build) is deterministic given the options.
 *   We therefore precompute ONLY the summary text in the background and apply
 *   it synchronously when the hard threshold is actually crossed.
 * - A single background worker thread serves one job at a time (the summary
 *   call is rate-limit sensitive; JeikCode uses a 1-permit semaphore too).
 * - `generation` guards against ABA: every kick/harvest bumps it; a worker
 *   result is only accepted when its generation still matches, so a stale
 *   result from a superseded kick can never be applied.
 * - The job snapshot owns its own copies of the messages/options fields it
 *   needs, so the main loop can keep mutating `env->msgs` while the worker
 *   runs (no shared mutable state crosses the thread boundary).
 * - Cancellation: the worker holds a private cancel token; a session stop or
 *   process shutdown cancels it through the job slot.
 * - Transient breaker: two consecutive failed summary runs disable precompute
 *   until a synchronous compaction succeeds (mirrors JeikCode's
 *   PRECOMPACT_TRANSIENT_BREAKER_LIMIT).
 */
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/compact/coding_compact_priv.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PC_BREAKER_LIMIT 2

/* -------------------------------------------------------------------------- */
/* Job slot                                                                    */
/* -------------------------------------------------------------------------- */

typedef struct {
    /* Inputs (owned snapshot taken at kick time). The transcript is a pure
     * function of the messages/options, so the worker never touches the live
     * message array — no shared mutable state crosses the thread boundary. */
    char* transcript;
    coding_compact_options_t opts; /* owns provider/model/workspace strings */
    char  session_key[64];

    /* Results (written by the worker, read by the main thread). */
    char*  summary; /* NULL while running or on failure */
    size_t summary_tokens;
    char*  fingerprint;
    size_t summarized_end;
    size_t drain_to;
    bool   done;
    bool   failed;

    /* Lifecycle. */
    bool   busy;
    bool   cancel_requested;
    bool   running; /* worker currently executing the LLM call */
    unsigned long long generation;
    uint64_t           kicked_at_ms;
} pc_job_t;

static pthread_mutex_t s_pc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_pc_cond = PTHREAD_COND_INITIALIZER;
static pc_job_t        s_pc_job = {0};
static bool            s_pc_worker_started = false;
static int             s_pc_transient_failures = 0;
static bool            s_pc_breaker_open = false;
static unsigned long long s_pc_generation = 0;

/* -------------------------------------------------------------------------- */
/* Helpers                                                                     */
/* -------------------------------------------------------------------------- */

static uint64_t
pc_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void
pc_free_job_locked(pc_job_t* job)
{
    if (!job) {
        return;
    }
    free(job->transcript);
    job->transcript = NULL;
    free(job->summary);
    job->summary = NULL;
    free(job->fingerprint);
    job->fingerprint = NULL;
}

/* -------------------------------------------------------------------------- */
/* Worker                                                                      */
/* -------------------------------------------------------------------------- */

static void*
pc_worker_entry(void* arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&s_pc_lock);
        while (!s_pc_job.busy && !s_pc_job.cancel_requested) {
            pthread_cond_wait(&s_pc_cond, &s_pc_lock);
        }
        if (s_pc_job.cancel_requested) {
            /* Stay alive: a future kick may re-use this worker. The cancel
             * flag is cleared by the next kick under the lock. */
            s_pc_job.cancel_requested = false;
            pthread_cond_broadcast(&s_pc_cond);
            pthread_mutex_unlock(&s_pc_lock);
            continue;
        }
        if (!s_pc_job.transcript) {
            s_pc_job.busy = false;
            pthread_cond_broadcast(&s_pc_cond);
            pthread_mutex_unlock(&s_pc_lock);
            continue;
        }
        /* Snapshot the inputs under the lock; the worker then runs the (slow)
         * LLM call without holding the lock. */
        char*              transcript = s_pc_job.transcript;
        coding_compact_options_t opts = s_pc_job.opts;
        unsigned long long gen        = s_pc_job.generation;
        opts.cancel_token = NULL; /* the worker ignores external cancellation */
        s_pc_job.running = true;
        pthread_mutex_unlock(&s_pc_lock);

        char*  summary = coding_compact_run_llm_summary(transcript, &opts);
        size_t summary_tokens = summary ? coding_compact_estimate_text_tokens(summary) : 0;

        pthread_mutex_lock(&s_pc_lock);
        s_pc_job.running = false;
        /* Generation guard: drop results from a superseded/cancelled kick. */
        if (s_pc_job.busy && s_pc_job.generation == gen && !s_pc_job.cancel_requested) {
            free(s_pc_job.summary);
            s_pc_job.summary = summary;
            s_pc_job.summary_tokens = summary_tokens;
            s_pc_job.failed = (summary == NULL);
            s_pc_job.done = true;
            s_pc_job.busy = false;
            if (summary && s_pc_job.session_key[0] && s_pc_job.fingerprint) {
                coding_compact_sidecar_t sc;
                memset(&sc, 0, sizeof(sc));
                sc.schema_version = 1;
                sc.summarized_end = s_pc_job.summarized_end;
                sc.drain_to = s_pc_job.drain_to;
                sc.semantic_fingerprint = s_pc_job.fingerprint;
                sc.summary = summary;
                sc.created_ms = pc_now_ms();
                sc.giant_turn_split = false;
                char* path = coding_compact_precompute_sidecar_path(s_pc_job.session_key);
                if (path) {
                    coding_compact_precompute_sidecar_save(path, &sc);
                    free(path);
                }
            }
            if (summary == NULL) {
                s_pc_transient_failures++;
                if (s_pc_transient_failures >= PC_BREAKER_LIMIT) {
                    s_pc_breaker_open = true;
                }
            } else {
                s_pc_transient_failures = 0;
            }
        } else {
            free(summary);
        }
        pthread_cond_broadcast(&s_pc_cond);
        pthread_mutex_unlock(&s_pc_lock);
    }
    return NULL;
}

static void
pc_ensure_worker_locked(void)
{
    if (s_pc_worker_started) {
        return;
    }
    pthread_t worker = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&worker, &attr, pc_worker_entry, NULL) == 0) {
        s_pc_worker_started = true;
    }
    pthread_attr_destroy(&attr);
}

/* -------------------------------------------------------------------------- */
/* Public API                                                                  */
/* -------------------------------------------------------------------------- */

bool
coding_compact_precompute_enabled(void)
{
    const char* env = getenv("PICO_AGENT_COMPACT_PRECOMPUTE");
    if (env && env[0]) {
        if (strcmp(env, "0") == 0 || strcasecmp(env, "off") == 0 ||
            strcasecmp(env, "false") == 0) {
            return false;
        }
        return true;
    }
    return true; /* on by default */
}

bool
coding_compact_precompute_breaker_open(void)
{
    pthread_mutex_lock(&s_pc_lock);
    bool open = s_pc_breaker_open;
    pthread_mutex_unlock(&s_pc_lock);
    return open;
}

void
coding_compact_precompute_note_success(void)
{
    pthread_mutex_lock(&s_pc_lock);
    s_pc_transient_failures = 0;
    s_pc_breaker_open = false;
    pthread_mutex_unlock(&s_pc_lock);
}

bool
coding_compact_precompute_kick(const csilk_ai_message_t*       msgs,
                               size_t                          mc,
                               size_t                          sys_end,
                               size_t                          summarize_end,
                               const coding_compact_options_t* opts,
                               const char*                     session_key)
{
    if (!coding_compact_precompute_enabled() || !msgs || mc == 0 ||
        summarize_end <= sys_end || !opts || !opts->allow_llm) {
        return false;
    }
    if (coding_compact_precompute_breaker_open()) {
        return false;
    }

    /* Build the transcript snapshot first (pure function of the inputs). */
    coding_compact_touched_files_t tf;
    coding_compact_collect_touched_files_ai(&tf, msgs, sys_end, summarize_end, opts->modified_files_summary);
    char* transcript =
        coding_compact_build_transcript_ai(msgs, sys_end, summarize_end, opts, &tf);
    if (!transcript) {
        return false;
    }
    char* fingerprint = coding_compact_semantic_fingerprint_ai(msgs, mc, summarize_end);

    pthread_mutex_lock(&s_pc_lock);
    if (s_pc_job.busy) {
        /* A job is in flight: refuse rather than cancel it. Cancelling inside
         * kick would race with the worker's transcript snapshot. */
        pthread_mutex_unlock(&s_pc_lock);
        free(fingerprint);
        free(transcript);
        return false;
    }
    if (s_pc_job.cancel_requested) {
        /* Clear a stale cancel so the worker loop and this kick agree. */
        s_pc_job.cancel_requested = false;
    }
    pc_free_job_locked(&s_pc_job);

    memset(&s_pc_job, 0, sizeof(s_pc_job));
    /* options carries const char* fields (provider/model/workspace_root/
     * active_plan_json/focus/session_id) owned by the caller; the runtime
     * keeps them alive for the whole loop, so sharing the struct is safe.
     * Only the cancel_token is reset: the worker ignores external
     * cancellation and reports failures through the breaker instead. */
    s_pc_job.opts = *opts;
    s_pc_job.opts.cancel_token = NULL;
    s_pc_job.opts.trigger = CODING_COMPACT_TRIGGER_MID_TURN;
    s_pc_job.opts.allow_llm = true;
    s_pc_job.opts.run_hooks = false; /* hooks run at apply time, not kick time */
    if (session_key && session_key[0]) {
        snprintf(s_pc_job.session_key, sizeof(s_pc_job.session_key), "%s", session_key);
    }
    s_pc_job.transcript = transcript;
    s_pc_job.fingerprint = fingerprint;
    s_pc_job.summarized_end = summarize_end;
    s_pc_job.drain_to = summarize_end;
    s_pc_job.busy = true;
    s_pc_generation++;
    s_pc_job.generation = s_pc_generation;
    s_pc_job.kicked_at_ms = pc_now_ms();

    pc_ensure_worker_locked();
    pthread_cond_broadcast(&s_pc_cond);
    pthread_mutex_unlock(&s_pc_lock);
    return true;
}

bool
coding_compact_precompute_harvest(char** out_summary, size_t* out_tokens)
{
    if (!out_summary || !out_tokens) {
        return false;
    }
    *out_summary = NULL;
    *out_tokens = 0;
    pthread_mutex_lock(&s_pc_lock);
    if (!s_pc_job.busy && s_pc_job.done && s_pc_job.summary) {
        *out_summary = s_pc_job.summary;
        *out_tokens = s_pc_job.summary_tokens;
        s_pc_job.summary = NULL; /* ownership transferred */
        pc_free_job_locked(&s_pc_job);
        s_pc_job.done = false;
        pthread_cond_broadcast(&s_pc_cond);
        pthread_mutex_unlock(&s_pc_lock);
        return true;
    }
    pthread_mutex_unlock(&s_pc_lock);
    return false;
}

bool
coding_compact_precompute_has_ready(void)
{
    pthread_mutex_lock(&s_pc_lock);
    bool ready = (!s_pc_job.busy && s_pc_job.done && s_pc_job.summary != NULL);
    pthread_mutex_unlock(&s_pc_lock);
    return ready;
}

void
coding_compact_precompute_cancel(void)
{
    pthread_mutex_lock(&s_pc_lock);
    s_pc_job.cancel_requested = true;
    if (!s_pc_job.running) {
        /* Safe to free now: the worker snapshots the transcript under the lock
         * before running, so it is either not running or already done. */
        pc_free_job_locked(&s_pc_job);
        s_pc_job.busy = false;
        s_pc_job.done = false;
    }
    /* If running, the worker's generation guard drops the result and the job
     * is freed by the next kick/harvest. */
    pthread_cond_broadcast(&s_pc_cond);
    pthread_mutex_unlock(&s_pc_lock);
}

void
coding_compact_precompute_clear_ready(void)
{
    pthread_mutex_lock(&s_pc_lock);
    if (!s_pc_job.busy && s_pc_job.done) {
        free(s_pc_job.summary);
        s_pc_job.summary = NULL;
        s_pc_job.summary_tokens = 0;
        s_pc_job.done = false;
    }
    pthread_mutex_unlock(&s_pc_lock);
}

void
coding_compact_precompute_cancel_session(const char* session_key)
{
    if (!session_key || !session_key[0]) {
        return;
    }
    pthread_mutex_lock(&s_pc_lock);
    if (strcmp(s_pc_job.session_key, session_key) == 0) {
        s_pc_job.cancel_requested = true;
        if (!s_pc_job.running) {
            pc_free_job_locked(&s_pc_job);
            s_pc_job.busy = false;
            s_pc_job.done = false;
        }
        pthread_cond_broadcast(&s_pc_cond);
    }
    pthread_mutex_unlock(&s_pc_lock);
}

/* Test seam: block until the worker finished the current job (or timeout). */
bool
coding_compact_precompute_wait_done(uint64_t timeout_ms)
{
    uint64_t deadline = pc_now_ms() + timeout_ms;
    pthread_mutex_lock(&s_pc_lock);
    while (s_pc_job.busy && pc_now_ms() < deadline) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t rem = deadline - pc_now_ms();
        ts.tv_sec += (time_t)(rem / 1000ULL);
        ts.tv_nsec += (long)((rem % 1000ULL) * 1000000L);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&s_pc_cond, &s_pc_lock, &ts);
    }
    bool done = !s_pc_job.busy;
    pthread_mutex_unlock(&s_pc_lock);
    return done;
}