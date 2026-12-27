/**
 * @file tool_metrics.c
 * @brief Per-tool execution metrics sidecar (JeikCode tool_metrics port).
 *
 * Observability-only: records NEVER enter the conversation or the provider
 * request, so prompt context / prefix caching stay byte-identical. Each
 * execution appends one JSONL line to <PICO_AGENT_HOME>/toolmetrics.jsonl
 * (best effort) and updates a bounded in-memory ring buffer.
 */
#include "services/ai/tools/tool_metrics.h"

#include <csilk/csilk.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TM_RING_MAX 256
#define TM_SIDECAR_MAX_BYTES (4 * 1024 * 1024)

static pthread_mutex_t s_tm_lock = PTHREAD_MUTEX_INITIALIZER;
static ai_tool_metric_t s_tm_ring[TM_RING_MAX];
static size_t           s_tm_ring_n = 0;
static size_t           s_tm_ring_next = 0;

static int64_t
tm_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

static bool
tm_get_home(char* out, size_t cap)
{
    const char* env_home = getenv("PICO_AGENT_HOME");
    if (env_home && env_home[0]) {
        return snprintf(out, cap, "%s", env_home) < (int)cap;
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        return snprintf(out, cap, "%s/.pico-agent", home) < (int)cap;
    }
    return false;
}

/* Append one JSONL record; best effort, silently skipped on any I/O issue.
 * Rotates the sidecar once it exceeds TM_SIDECAR_MAX_BYTES. */
static void
tm_append_sidecar(const ai_tool_metric_t* m)
{
    char home[PATH_MAX];
    if (!tm_get_home(home, sizeof(home))) {
        return;
    }
    char path[PATH_MAX + 32];
    if (snprintf(path, sizeof(path), "%s/toolmetrics.jsonl", home) >= (int)sizeof(path)) {
        return;
    }
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > TM_SIDECAR_MAX_BYTES) {
        /* Rotate: drop the oversized sidecar; the next append re-creates it.
         * Bounded growth without a background compaction worker. */
        (void)remove(path);
    }
    FILE* f = fopen(path, "ae");
    if (!f) {
        return;
    }
    fprintf(f,
            "{\"v\":1,\"ts_ms\":%lld,\"duration_ms\":%lld,\"user_id\":%lld,"
            "\"session_id\":%lld,\"tool\":\"%s\",\"result_bytes\":%zu,"
            "\"is_error\":%s,\"truncated\":%s}\n",
            (long long)m->ts_ms,
            (long long)m->duration_ms,
            (long long)m->user_id,
            (long long)m->session_id,
            m->tool,
            m->result_bytes,
            m->is_error ? "true" : "false",
            m->truncated ? "true" : "false");
    fclose(f);
}

void
ai_tool_metric_record(const ai_tool_metric_t* metric)
{
    if (!metric) {
        return;
    }
    ai_tool_metric_t entry = *metric;
    if (entry.ts_ms == 0) {
        entry.ts_ms = tm_now_ms();
    }
    if (!entry.tool[0]) {
        snprintf(entry.tool, sizeof(entry.tool), "%s", "unknown");
    }

    pthread_mutex_lock(&s_tm_lock);
    if (s_tm_ring_n < TM_RING_MAX) {
        s_tm_ring[s_tm_ring_n++] = entry;
    } else {
        s_tm_ring[s_tm_ring_next] = entry;
        s_tm_ring_next = (s_tm_ring_next + 1) % TM_RING_MAX;
    }
    pthread_mutex_unlock(&s_tm_lock);

    tm_append_sidecar(&entry);
}

const ai_tool_metric_t*
ai_tool_metrics_get_recent(size_t* count)
{
    static _Thread_local ai_tool_metric_t tls_snap[TM_RING_MAX];
    pthread_mutex_lock(&s_tm_lock);
    size_t n = s_tm_ring_n < TM_RING_MAX ? s_tm_ring_n : TM_RING_MAX;
    if (n > 0) {
        memcpy(tls_snap, s_tm_ring, n * sizeof(ai_tool_metric_t));
    }
    pthread_mutex_unlock(&s_tm_lock);
    if (count) {
        *count = n;
    }
    return tls_snap;
}

void
ai_tool_metrics_reset(bool remove_sidecar)
{
    pthread_mutex_lock(&s_tm_lock);
    s_tm_ring_n = 0;
    s_tm_ring_next = 0;
    pthread_mutex_unlock(&s_tm_lock);
    if (remove_sidecar) {
        char home[PATH_MAX];
        if (tm_get_home(home, sizeof(home))) {
            char path[PATH_MAX + 32];
            if (snprintf(path, sizeof(path), "%s/toolmetrics.jsonl", home) < (int)sizeof(path)) {
                (void)remove(path);
            }
        }
    }
}

/* Best-effort "truncated":true detection (tolerates optional whitespace
 * around the colon; observability-only heuristic). */
static bool
tm_result_truncated(const char* result_json)
{
    if (!result_json) {
        return false;
    }
    const char* p = strstr(result_json, "\"truncated\"");
    if (!p) {
        return false;
    }
    p += strlen("\"truncated\"");
    while (*p == ' ' || *p == '\t' || *p == ':') {
        p++;
    }
    return strncmp(p, "true", 4) == 0;
}

/* A result is an error when it is NULL/empty or carries a truthy "error"
 * field (mirrors the dispatcher's ai_tool_result_is_error semantics). */
static bool
tm_result_is_error(const char* result_json)
{
    if (!result_json || !result_json[0]) {
        return true;
    }
    csilk_json_t* parsed = csilk_json_parse(result_json);
    if (!parsed) {
        return false;
    }
    bool is_err = false;
    if (csilk_json_is_object(parsed)) {
        const csilk_json_t* err_v = csilk_json_get(parsed, "error");
        if (err_v && !csilk_json_is_null(err_v) &&
            !(csilk_json_is_bool(err_v) && !csilk_json_bool_value(err_v))) {
            is_err = true;
        }
    }
    csilk_json_free(parsed);
    return is_err;
}

void
ai_tool_metric_record_exec(int64_t user_id, int64_t session_id, const char* tool_name,
                           const char* result, const struct timespec* start_ts)
{
    struct timespec end_ts;
    clock_gettime(CLOCK_MONOTONIC, &end_ts);
    ai_tool_metric_t tm = {0};
    tm.ts_ms = (int64_t)time(NULL) * 1000;
    if (start_ts) {
        tm.duration_ms =
            (end_ts.tv_sec - start_ts->tv_sec) * 1000 +
            (end_ts.tv_nsec - start_ts->tv_nsec) / 1000000;
    }
    tm.user_id = user_id;
    tm.session_id = session_id;
    snprintf(tm.tool, sizeof(tm.tool), "%s", tool_name ? tool_name : "unknown");
    tm.result_bytes = result ? strlen(result) : 0;
    tm.is_error = tm_result_is_error(result);
    tm.truncated = tm_result_truncated(result);
    ai_tool_metric_record(&tm);
}

bool
ai_tool_metric_capture_start(struct timespec* out)
{
    if (!out) {
        return false;
    }
    return clock_gettime(CLOCK_MONOTONIC, out) == 0;
}