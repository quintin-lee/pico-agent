#pragma once
#include "csilk/csilk.h"
#include "services/ai/runtime/context.h"
#include <stdint.h>

/**
 * @brief Check whether token usage has reached the 80% budget threshold; if so, asynchronously generate a session summary.
 *
 * Called after each turn in loop.c's Agent loop. If `ctx->stats.total_tokens >=
 * ctx->limits.token_budget * 0.8`, spawns a detached thread:
 * 1. Read this session's recent N messages + existing summary and build a prompt on the current (main) thread
 * 2. Worker thread only calls the LLM to generate a new summary and stages the result in-process (no DB access)
 * 3. Main thread writes back to `ai_session_summaries` on the next interaction (ai_summary_flush_pending)
 *
 * The reason worker is completely detached from the DB: the csilk single-connection SQLite pool shared with the
 * request thread cannot be safely read/written across threads (no thread-safe connection pool).
 * The state table has an internal mutex + per-session reentry flag to avoid high-frequency duplicate triggers;
 * this function first flushes the session's staged summary.
 *
 * @param pool database pool (may be NULL, skipped then)
 * @param ctx  AI runtime context (provides user_id, session_id, limits, stats, provider_id, model_name)
 */
void ai_summary_maybe_trigger(csilk_db_pool_t* pool, ai_runtime_context_t* ctx);

/**
 * @brief Throttled trigger of a lightweight 1-2 sentence topic summary after a short/medium conversation (>=4 turns / >=8 messages).
 *
 * The summary is also stored in ai_session_summaries and enqueued into the Qdrant `session_summary` vector index,
 * so short/medium conversations can also be recalled by `search_past_sessions` hybrid retrieval. Does not re-trigger memory distillation.
 */
void ai_summary_maybe_trigger_topic(csilk_db_pool_t* pool, ai_runtime_context_t* ctx);

/**
 * @brief Serially persist a session's staged async summary (called by the main thread)
 *
 * Should be called before every summary read (context injection) or new summary trigger, ensuring the
 * 'generate -> persist' chain is always completed by the request thread and never shares a connection with worker threads.
 *
 * @param pool database pool (skipped when NULL)
 * @param session_id session ID (skipped when <=0)
 */
void ai_summary_flush_pending(csilk_db_pool_t* pool, int64_t session_id);

/**
 * @brief Flush all sessions' staged async summaries during periodic maintenance (called by the main thread)
 */
void ai_summary_flush_all_pending(csilk_db_pool_t* pool);

/**
 * @brief Initialize the async summary worker thread pool (2 resident threads)
 */
void ai_summary_pool_init(void);

/**
 * @brief Gracefully shut down the async summary thread pool and clean up pending tasks and staged memory
 */
void ai_summary_pool_shutdown(void);

/**
 * @brief Get the current number of queued tasks (for tests and metrics)
 */
size_t ai_summary_pool_queue_count(void);

/**
 * @brief Get the current number of occupied staging slots (for tests and metrics)
 */
size_t ai_summary_pending_slots_count(void);

/**
 * @brief Enqueue a test task into the thread pool (tests only)
 */
int ai_summary_pool_enqueue_test_task(int64_t session_id, int64_t user_id, const char* prompt);
