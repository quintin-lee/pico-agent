/**
 * @file memory_distill.h
 * @brief Background async distillation engine for candidate long-term memories (single-connection SQLite thread safety: worker only calls LLM, main thread serializes persistence as candidates)
 */
#pragma once
#include "common/pool_fwd.h"

#include "csilk/csilk.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MF_AI_MEMORY_MAX_CANDIDATES_PER_USER 20

void ai_memory_distill_pool_init(void);
void ai_memory_distill_pool_shutdown(void);

/**
 * @brief Main thread: serially persist distilled candidate memories as status='candidate'
 */
void ai_memory_distill_flush_pending(csilk_db_pool_t* pool);

/**
 * @brief Parse the LLM-returned candidate memory JSON array (supports markdown fenced JSON), returning at most 3 valid structured objects
 * @return caller must csilk_json_free; NULL when no valid entries
 */
csilk_json_t* ai_memory_distill_parse_response(const char* raw_text);

/**
 * @brief Main thread: snapshot a session's recent messages and existing memories, async-enqueue background distillation of candidate long-term memories
 * @return 0 enqueued or skipped, -1 invalid parameters/queue full
 */
int ai_memory_distill_enqueue_session(csilk_db_pool_t* pool, int64_t user_id, int64_t session_id);

/**
 * @brief Lightweight auto-distillation trigger after a conversation completes (message count/interval throttling + preference signal-word detection)
 */
void ai_memory_distill_maybe_trigger(csilk_db_pool_t* pool, int64_t user_id, int64_t session_id);

/**
 * @brief Reset auto-distillation throttle state (for unit tests only)
 */
void ai_memory_distill_reset_throttle(void);

/**
 * @brief Stage a set of parsed candidate memories for flush tests (for unit tests only; takes ownership of items)
 */
void ai_memory_distill_stage_test_items(int64_t       user_id,
                                        int64_t       session_id,
                                        csilk_json_t* items);

#ifdef __cplusplus
}
#endif
