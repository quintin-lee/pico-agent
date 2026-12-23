/**
 * @file user_memory.h
 * @brief Long-term memory sanitization, key normalization and hybrid retrieval engine
 */
#pragma once
#include "common/pool_fwd.h"

#include "csilk/csilk.h"
#include "services/ai/tools/mask.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Validate memory kind (profile / preference / rule / fact)
 */
bool ai_user_memory_validate_kind(const char* kind);

/**
 * @brief Normalize a memory key (when raw_key is empty or non-ASCII, generate a deterministic mem_<hash> from the title)
 */
void ai_user_memory_normalize_key(const char* raw_key,
                                  const char* fallback_title,
                                  char*       out,
                                  size_t      out_sz);

/**
 * @brief Sanitize memory text against prompt injection (remove control chars, collapse whitespace and escape marker fences)
 */
void ai_user_memory_sanitize_text(const char* in, char* out, size_t out_sz);

/**
 * @brief Load and format a user's long-term memories and inject them into the bounded runtime context
 * @return bytes written (excluding trailing NUL); 0 if no enabled memories or on error
 */
size_t ai_user_memory_format_prompt(
    csilk_db_pool_t* pool, int64_t user_id, char* out_buf, size_t out_sz);

/**
 * @brief Rank by relevance to the current query (pinned guaranteed + rule/profile weights + keyword overlap) and take Top-K long-term memories
 */
size_t ai_user_memory_format_prompt_for_query(csilk_db_pool_t*       pool,
                                              int64_t     user_id,
                                              const char* query,
                                              size_t      max_items,
                                              char*       out_buf,
                                              size_t      out_sz);

/**
 * @brief Full hybrid retrieval entry (pinned guaranteed + stopword/domain intent expansion + Qdrant RRF fusion + privacy redaction + hit stats)
 * @param out_injected_items optional output array of injected item metadata (caller csilk_json_free)
 */
size_t ai_user_memory_retrieve_prompt(csilk_db_pool_t*             pool,
                                      int64_t           user_id,
                                      const char*       query,
                                      const char*       page_context_hint,
                                      ai_privacy_mode_t privacy_mode,
                                      size_t            max_items,
                                      char*             out_buf,
                                      size_t            out_sz,
                                      csilk_json_t**    out_injected_items);

/**
 * @brief Build a multi-turn memory retrieval query from recent history user messages (completing short phrases / coreference context)
 */
void ai_user_memory_build_multiturn_query(const csilk_json_t* history,
                                          const char*         current_query,
                                          char*               out,
                                          size_t              out_sz);

#ifdef __cplusplus
}
#endif
