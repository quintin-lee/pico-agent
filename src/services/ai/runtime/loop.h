/**
 * @file loop.h
 * @brief AI Runtime loop public contract.
 *
 * THREAD-SAFETY CONTRACT for ai_runtime_callbacks_t consumers:
 *
 *  - Stream/turn-lifecycle callbacks (on_text_chunk, on_thinking_chunk,
 *    on_error, on_retry, on_done, on_message_persisted, on_compact,
 *    on_segment) are invoked on the RUNTIME THREAD that owns the turn.
 *  - Parallel tool-dispatch callbacks (on_tool_output_chunk, on_file_diff,
 *    on_plan_update, on_tool_result, on_tool_call) MAY be invoked
 *    CONCURRENTLY from multiple worker threads (see
 *    loop_dispatch_parallel.c: each parallel tool task forwards its own
 *    on_output_chunk/on_file_diff/on_plan_update), and may also interleave
 *    with stream callbacks on the runtime thread.
 *  - Therefore EVERY callback must be re-entrant and thread-safe with
 *    respect to any state it shares with other callbacks or with the host
 *    (e.g. the TUI's app->state_lock, app_server's srv->state_lock).
 *    udata lifetime spans the whole run; the runtime never calls back after
 *    ai_runtime_execute* returns.
 *  - Blocking callbacks (on_approval_request, on_user_input_request) run on
 *    the runtime thread and may block for user interaction; they must not
 *    dead-lock against locks held by the concurrent callbacks above.
 */

#pragma once
#include "csilk/csilk.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/error.h"
#include "services/ai/runtime/limits.h"
#include "services/ai/coding/context/coding_types.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Unified runtime callback set.
 *
 * Threading model (see the file-level THREAD-SAFETY CONTRACT above):
 * streaming/lifecycle callbacks run on the runtime thread; the parallel
 * tool-dispatch callbacks (marked below) may run concurrently on worker
 * threads and MUST be safe against that interleaving.
 */
typedef struct {
    void (*on_text_chunk)(const char* chunk, void* udata);
    void (*on_thinking_chunk)(const char* chunk, void* udata);
    /** Parallel-dispatch: may be invoked concurrently from worker threads. */
    void (*on_tool_call)(const char* id, const char* name, const char* args_json, void* udata);
    /** Parallel-dispatch: may be invoked concurrently from worker threads. */
    void (*on_tool_result)(const char* id, const char* name, const char* result_json, void* udata);
    void (*on_error)(const ai_runtime_status_t* status, void* udata);
    /** Callback on automatic retry after a model call failure (attempt is 1..max_retries, may be NULL) */
    void (*on_retry)(int attempt, int max_retries, int delay_ms, const char* reason, void* udata);
    void (*on_done)(const ai_runtime_stats_t* stats, void* udata);
    /** Callback on message persistence completion (carries real DB ID after assistant row is stored, may be NULL) */
    void (*on_message_persisted)(const char* role, int64_t message_id, void* udata);
    /** Coding tool real-time output callback (stdout/stderr, may be NULL).
     *  Parallel-dispatch: may be invoked concurrently from worker threads. */
    void (*on_tool_output_chunk)(const char* call_id, const char* stream, const char* chunk, void* udata);
    /** Coding tool in-loop blocking approval callback (returns 0 when out_decision is written, may be NULL) */
    int (*on_approval_request)(const ai_approval_request_t* req,
                               ai_approval_decision_t*      out_decision,
                               char*                        out_feedback,
                               size_t                       feedback_cap,
                               void*                        udata);
    /** Coding file patch diff callback (may be NULL).
     *  Parallel-dispatch: may be invoked concurrently from worker threads. */
    void (*on_file_diff)(const char* call_id, const char* path, const char* diff_text, void* udata);
    /** Coding task plan update callback (may be NULL).
     *  Parallel-dispatch: may be invoked concurrently from worker threads. */
    void (*on_plan_update)(const char* call_id, const char* plan_json, void* udata);
    /** Coding structured user Q&A callback (request_user_input, returns 0 when out_answers_json is written, may be NULL) */
    int (*on_user_input_request)(const char* call_id,
                                 const char* questions_json,
                                 char*       out_answers_json,
                                 size_t      answers_cap,
                                 void*       udata);
    /** In-turn Steering poll callback (called after each batch of tool executions; returns true with non-empty out_msg to inject a user message immediately) */
    bool (*on_steer_poll)(char* out_msg, size_t cap, void* udata);
    /** Context compaction event callback (mid_turn / overflow / auto / manual, may be NULL) */
    void (*on_compact)(const char* trigger,
                       const char* strategy,
                       size_t      messages_compacted,
                       size_t      tokens_before,
                       size_t      tokens_after,
                       const char* summary,
                       void*       udata);
    /** Auto-continuation segment boundary callback (may be NULL) */
    void (*on_segment)(int                       segment_completed,
                       int                       max_segments,
                       int                       segment_iterations,
                       int                       total_iterations,
                       const ai_runtime_stats_t* stats,
                       void*                     udata);
} ai_runtime_callbacks_t;

typedef struct {
    char*               final_content; /**< final text output (caller must free) */
    ai_runtime_status_t status;        /**< execution status */
    ai_runtime_stats_t  stats;         /**< runtime metrics */
} ai_runtime_result_t;

/**
 * @brief Execute the unified AI Runtime streaming/event-driven Agent loop
 * @param pool database connection pool (may be NULL)
 * @param ctx runtime context container
 * @param cbs event callback set
 * @param user_data user data pointer passed to callbacks
 * @return ai_runtime_status_t terminal status object
 */
ai_runtime_status_t ai_runtime_execute_stream(csilk_db_pool_t*              pool,
                                              ai_runtime_context_t*         ctx,
                                              const ai_runtime_callbacks_t* cbs,
                                              void*                         user_data);

/**
 * @brief Execute the unified AI Runtime synchronous blocking Agent loop
 * @param pool database connection pool (may be NULL)
 * @param ctx runtime context container
 * @param out_trace [out] optional output. When ctx->trace is NULL, ownership of the trace
 *                  auto-created by Runtime is transferred to the caller (returned via *out_trace,
 *                  caller must ai_trace_free); if ctx->trace is already set then *out_trace = ctx->trace
 *                  (no ownership transfer, caller does not free). Pass NULL to discard the auto-created trace.
 * @return ai_runtime_result_t result object with full output text and execution metrics
 */
ai_runtime_result_t
ai_runtime_execute(csilk_db_pool_t* pool, ai_runtime_context_t* ctx, ai_trace_t** out_trace);

/**
 * @brief Execute synchronously and additionally forward tool event callbacks (text collection still done internally).
 */
ai_runtime_result_t ai_runtime_execute_with_callbacks(csilk_db_pool_t*              pool,
                                                      ai_runtime_context_t*         ctx,
                                                      const ai_runtime_callbacks_t* extra_cbs,
                                                      void*                         extra_udata,
                                                      ai_trace_t**                  out_trace);

/**
 * @brief Check whether a tool is a stateless network tool with no DB dependency
 */
bool is_stateless_network_tool(const char* name);

/**
 * @brief Check whether a batch of tool calls qualifies for full parallel dispatch
 */
bool ai_parallel_batch_eligible(const char* const* names, size_t count);

typedef struct {
    size_t start;
    size_t count;
    bool   parallel;
} ai_tool_dispatch_run_t;

/**
 * @brief Partition a sequence of tool calls into maximal consecutive parallel
 *        read-only runs (>=2 eligible calls) and serial barrier runs (size 1).
 * @param eligible Array of length n_calls where eligible[i] indicates call i is
 *                 parallel-safe and needs no interactive approval.
 * @param n_calls  Total tool calls.
 * @param out_runs Caller-provided array of size at least n_calls.
 * @return Number of runs written to out_runs.
 */
size_t ai_loop_partition_tool_runs(const bool*             eligible,
                                   size_t                  n_calls,
                                   ai_tool_dispatch_run_t* out_runs);

/**
 * @brief Parse optional Retry-After / "try again in Xs" hint from an error message (in ms),
 *        or return -1 if none found.
 */
long ai_loop_parse_retry_after_ms(const char* emsg);

/**
 * @brief Compute retry backoff delay in ms with optional Retry-After override and bounded jitter.
 *        jitter_unit in [0.0, 1.0] scales jitter deterministically (pass < 0 for automatic PRNG jitter).
 */
long ai_loop_compute_retry_delay_ms(int attempt, const char* emsg, double jitter_unit);

/**
 * @brief Execute a two-tool batch concurrently/serially (test and high-level helper)
 */
int ai_tools_execute_parallel_batch(int64_t             user_id,
                                    int64_t             session_id,
                                    const char*         name1,
                                    const csilk_json_t* a1,
                                    const char*         name2,
                                    const csilk_json_t* a2,
                                    char**              out1,
                                    char**              out2);

/* Compatible with the old signature */
typedef void (*ai_stream_chunk_cb)(const char* chunk, void* user_data);
typedef struct {
    int64_t            user_id;
    int64_t            session_id;
    const char*        user_prompt;
    const char*        provider_id;
    const char*        model_name;
    int                max_turns;
    ai_stream_chunk_cb on_chunk;
    void*              user_data;
} ai_loop_options_t;

char* ai_runtime_run_loop(csilk_db_pool_t* pool, const ai_loop_options_t* opts, ai_trace_t* trace);

/**
 * @brief Wrap untrusted content from external tools in structured XML isolation and escape closing tags
 */
char* ai_sanitize_untrusted_content(const char* tool_name, const char* raw_content);

/**
 * @brief Remove or defend against Markdown image links ![...](...) that could be used for covert data exfiltration
 */
char* ai_strip_markdown_images(const char* text);

/**
 * @brief Get system-level safety instructions defending against external prompt injection
 */
const char* ai_get_security_guardrail_prompt(void);

/**
 * @brief Get clean prompt-injection safety instructions tailored for local Coding Agents
 */
const char* ai_get_coding_security_guardrail_prompt(void);

#ifdef __cplusplus
}
#endif
