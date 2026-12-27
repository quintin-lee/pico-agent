#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int64_t     ts_ms;      /* epoch milliseconds at execution start   */
    int64_t     duration_ms; /* wall-clock execution duration           */
    int64_t     user_id;
    int64_t     session_id;
    char        tool[64];
    size_t      result_bytes;
    bool        is_error;
    bool        truncated;  /* result carried a truncation marker      */
} ai_tool_metric_t;

/**
 * @brief Record one tool execution metric (observability-only sidecar).
 *
 * Mirrors JeikCode's tool_metrics sidecar: records NEVER enter the conversation
 * or the provider request, so prompt context / prefix caching stay byte-identical.
 * The record is appended to `<PICO_AGENT_HOME>/toolmetrics.jsonl` (best effort;
 * silently skipped when the home dir is unavailable) and kept in a bounded
 * in-memory ring buffer readable via ai_tool_metrics_get_recent.
 *
 * Hot path cost target: one mutex + one small write; no allocation on the
 * caller's thread beyond the internal ring copy.
 */
void ai_tool_metric_record(const ai_tool_metric_t* metric);

/**
 * @brief Snapshot of the most recent metrics (newest last). Thread-safe; the
 *        returned pointer is valid until the next record call.
 */
const ai_tool_metric_t* ai_tool_metrics_get_recent(size_t* count);

/** @brief Test seam: clear the in-memory ring and (optionally) the sidecar. */
void ai_tool_metrics_reset(bool remove_sidecar);

/**
 * @brief Record one completed tool execution from the dispatcher hot path.
 *
 * Computes the duration from `start_ts` (CLOCK_MONOTONIC), derives the
 * error/truncation flags from the serialized result, and forwards the record
 * to ai_tool_metric_record. `result` may be NULL (treated as an error with
 * zero bytes). Observability-only: never enters the conversation.
 */
void ai_tool_metric_record_exec(int64_t user_id, int64_t session_id, const char* tool_name,
                                const char* result, const struct timespec* start_ts);

/**
 * @brief Capture a CLOCK_MONOTONIC timestamp before tool execution.
 * @return true on success (timestamp stored in *out), false on failure.
 */
bool ai_tool_metric_capture_start(struct timespec* out);

#ifdef __cplusplus
}
#endif