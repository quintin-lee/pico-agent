#pragma once

#include "csilk/csilk.h"
#include "csilk/drivers/ai.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CODING_COMPACT_TRIGGER_MANUAL = 0,
    CODING_COMPACT_TRIGGER_AUTO = 1,
    CODING_COMPACT_TRIGGER_MID_TURN = 2,
    CODING_COMPACT_TRIGGER_OVERFLOW = 3
} coding_compact_trigger_t;

typedef enum {
    CODING_COMPACT_STRATEGY_NONE = 0,
    CODING_COMPACT_STRATEGY_MICRO = 1,
    CODING_COMPACT_STRATEGY_LLM = 2,
    CODING_COMPACT_STRATEGY_HEURISTIC = 3
} coding_compact_strategy_t;

typedef struct {
    coding_compact_trigger_t trigger;
    const char*              focus;
    const char*              provider;
    const char*              model;
    const char*              workspace_root;
    const char*              session_id;
    const char*              active_plan_json;
    const char*              modified_files_summary;
    int                      context_window;
    int                      auto_compact_pct;
    size_t                   keep_recent_tokens;
    size_t                   keep_min_messages;
    bool                     allow_llm;
    bool                     run_hooks;
    volatile bool*           cancel_token;
} coding_compact_options_t;

typedef struct {
    coding_compact_strategy_t strategy;
    bool                      compacted;
    bool                      blocked_by_hook;
    char                      block_reason[256];
    size_t                    messages_before;
    size_t                    messages_after;
    size_t                    messages_compacted;
    size_t                    tool_outputs_pruned;
    size_t                    tokens_before;
    size_t                    tokens_after;
    char*                     summary;
    char                      trigger_name[24];
    char                      strategy_name[24];
} coding_compact_result_t;

void        coding_compact_options_init(coding_compact_options_t* opts);
void        coding_compact_result_free(coding_compact_result_t* res);
const char* coding_compact_trigger_to_string(coding_compact_trigger_t t);
const char* coding_compact_strategy_to_string(coding_compact_strategy_t s);

int coding_compact_model_context_window(const char* model_name);
int coding_compact_resolve_context_window_for_model(int         configured_window,
                                                    const char* model_name);
int coding_compact_resolve_context_window(int configured_window);
int coding_compact_resolve_threshold_pct(int configured_pct);

size_t coding_compact_estimate_text_tokens(const char* text);
size_t coding_compact_estimate_json_msg_tokens(const csilk_json_t* msg);
size_t coding_compact_estimate_history_tokens(const csilk_json_t* history);
size_t coding_compact_estimate_ai_messages_tokens(const csilk_ai_message_t* msgs, size_t mc);
size_t coding_compact_effective_context_tokens(size_t est_tokens, int last_api_prompt_tokens);
int    coding_compact_adjust_prompt_tokens(int old_prompt_tokens, size_t est_before, size_t est_after);

/**
 * @brief Tier 1 micro-compaction on a live heap-owned csilk_ai_message_t array.
 *        Shrinks older tool outputs exceeding min_bytes_to_prune to compact previews.
 *
 *        Cache-friendly invariants (monotonic stub design):
 *        - Stubs are deterministic and far below the minimum collapse size, so
 *          re-running is a byte-identical noop (already-stubbed content is skipped).
 *        - min_bytes_to_prune is clamped up to the minimum collapse size (500 B).
 *        - The frozen prompt prefix (system messages through the first real user
 *          turn) is never rewritten (sacred floor).
 * @return Number of tool outputs pruned.
 */
size_t coding_compact_micro_ai_messages(csilk_ai_message_t* msgs,
                                        size_t              mc,
                                        size_t              keep_recent_msgs,
                                        size_t              min_bytes_to_prune,
                                        size_t*             out_bytes_saved,
                                        size_t*             out_bytes_before,
                                        size_t*             out_bytes_after);

/**
 * @brief Tier 1 micro-compaction on a mutable JSON message history array.
 *        Replaces *history_ptr if any tool outputs were pruned.
 *        Same monotonic-stub and sacred-floor invariants as the AI-message variant.
 * @return Number of tool outputs pruned.
 */
size_t coding_compact_micro_history(csilk_json_t** history_ptr,
                                    size_t         keep_recent_msgs,
                                    size_t         min_bytes_to_prune,
                                    size_t*        out_bytes_saved,
                                    size_t*        out_bytes_before,
                                    size_t*        out_bytes_after);

/**
 * @brief Tier 2/3 full compaction on a JSON message history array.
 *        Protects tool_calls/tool pairs, preserves leading system messages,
 *        injects pico_compact boundary metadata, and fires PreCompact/PostCompact hooks.
 * @return 0 on success (including no-op or hook-blocked; inspect out_res), -1 on fatal error.
 */
int coding_compact_history(csilk_json_t**                  history_ptr,
                           const coding_compact_options_t* opts,
                           coding_compact_result_t*        out_res);

/**
 * @brief Tier 2/3 full compaction on a live heap-owned csilk_ai_message_t array.
 *        All messages in (*msgs_ptr)[0..*mc_ptr-1] MUST have heap-owned content/tool_call_id/tool_calls.
 * @return 0 on success (including no-op or hook-blocked; inspect out_res), -1 on fatal error.
 */
int coding_compact_ai_messages(csilk_ai_message_t**            msgs_pptr,
                               size_t*                         mc_ptr,
                               const coding_compact_options_t* opts,
                               coding_compact_result_t*        out_res);

/**
 * @brief Same as coding_compact_ai_messages but applies a precomputed LLM
 *        summary (from coding_compact_precompute_harvest) instead of making
 *        a synchronous LLM call. The summary replaces the window
 *        [sys_end, summarize_end) as-is; hooks, bridge message and result
 *        bookkeeping are identical to the synchronous path.
 * @return 0 on success (including no-op; inspect out_res), -1 on fatal error.
 */
int coding_compact_ai_messages_precomputed(csilk_ai_message_t**            msgs_pptr,
                                           size_t*                         mc_ptr,
                                           const coding_compact_options_t* opts,
                                           const char*                     summary,
                                           coding_compact_result_t*        out_res);

/**
 * @brief Public wrapper for the compaction split-point computation so runtime
 *        callers (pre-compaction kick) can derive the summarize window without
 *        depending on the compact module's private header.
 */
size_t coding_compact_compute_split_ai_pub(const csilk_ai_message_t*       msgs,
                                           size_t                          n,
                                           size_t                          sys_end,
                                           size_t                          tokens_before,
                                           const coding_compact_options_t* opts);

/**
 * @brief Export a session-compatible JSON history array from live AI messages
 *        after a mid-turn or overflow full compaction.
 * @return Newly allocated JSON array owned by caller, or NULL if no summary found.
 */
csilk_json_t* coding_compact_export_history_from_ai_messages(const csilk_ai_message_t* msgs,
                                                             size_t                    mc,
                                                             const char*               trigger_name,
                                                             const char*               strategy_name,
                                                             size_t                    messages_compacted,
                                                             size_t                    tokens_before,
                                                             size_t                    tokens_after,
                                                             const char*               focus);

/* -------------------------------------------------------------------------- */
/* Async pre-compaction (coding_compact_precompute.c)                          */
/* -------------------------------------------------------------------------- */

/**
 * @brief Kick a background LLM summary job for the message window
 *        [sys_end, summarize_end). The job snapshots the transcript at kick
 *        time; the main loop keeps running while the worker generates the
 *        summary. Only one job may be in flight; a kick while busy is a no-op.
 *
 *        Disabled by PICO_AGENT_COMPACT_PRECOMPUTE=0/off/false, and by the
 *        transient breaker after two consecutive failed summary runs.
 * @return true when a job was kicked.
 */
bool coding_compact_precompute_kick(const csilk_ai_message_t*       msgs,
                                    size_t                          mc,
                                    size_t                          sys_end,
                                    size_t                          summarize_end,
                                    const coding_compact_options_t* opts,
                                    const char*                     session_key);

/**
 * @brief Harvest a completed precomputed summary (ownership transferred to
 *        the caller). Returns false when no ready result exists.
 */
bool coding_compact_precompute_harvest(char** out_summary, size_t* out_tokens);

/** @brief Cancel any in-flight job (session stop / shutdown). */
void coding_compact_precompute_cancel(void);

/** @brief True when the transient breaker is open (no kicks until reset). */
bool coding_compact_precompute_breaker_open(void);

/** @brief Reset the transient breaker after a successful synchronous compaction. */
void coding_compact_precompute_note_success(void);

/** @brief Feature flag: PICO_AGENT_COMPACT_PRECOMPUTE (default on). */
bool coding_compact_precompute_enabled(void);

/* -------------------------------------------------------------------------- */
/* Precompute sidecar persistence, lifecycle & semantic fingerprint            */
/* -------------------------------------------------------------------------- */

typedef struct {
    unsigned schema_version;
    size_t   summarized_end;
    size_t   drain_to;
    char*    semantic_fingerprint;
    char*    summary;
    uint64_t created_ms;
    bool     giant_turn_split;
} coding_compact_sidecar_t;

/**
 * @brief SHA-256 hex fingerprint of msgs[0..summarized_end). Tool output
 *        bodies are deliberately skipped so benign micro-folding never
 *        invalidates a precomputed summary, while edits/rewinds do.
 *        Caller owns the returned 64-char string.
 */
char* coding_compact_semantic_fingerprint_ai(const csilk_ai_message_t* msgs,
                                             size_t                    mc,
                                             size_t                    summarized_end);

/** @brief Sidecar path under <PICO_AGENT_HOME>/precompact/. Caller frees. */
char* coding_compact_precompute_sidecar_path(const char* session_id);
void  coding_compact_sidecar_free(coding_compact_sidecar_t* sc);
bool  coding_compact_precompute_sidecar_save(const char*                   path,
                                             const coding_compact_sidecar_t* sc);
/** Tolerant load; corrupt/unsupported files are removed and return false. */
bool coding_compact_precompute_sidecar_load(const char* path, coding_compact_sidecar_t* out);

/**
 * @brief Harvest a ready precompute summary validated against CURRENT history
 *        (bounds + semantic fingerprint). Cold-restores a persisted sidecar
 *        for session_id after a restart. Stale sidecars are deleted.
 */
bool coding_compact_precompute_harvest_session(const char*              session_id,
                                               const csilk_ai_message_t* msgs,
                                               size_t                   mc,
                                               char**                   out_summary,
                                               size_t*                  out_tokens);
bool coding_compact_precompute_invalidate_session(const char*              session_id,
                                                  const csilk_ai_message_t* msgs,
                                                  size_t                   mc);
void coding_compact_precompute_purge_session(const char* session_id);
void coding_compact_precompute_purge_all(void);

/* -------------------------------------------------------------------------- */
/* Giant-turn split target & cold-cache policy                                 */
/* -------------------------------------------------------------------------- */

bool coding_compact_split_is_safe_ai(const csilk_ai_message_t* msgs, size_t mc, size_t idx);
bool coding_compact_compute_precompute_target_ai(const csilk_ai_message_t*       msgs,
                                                 size_t                          mc,
                                                 size_t                          sys_end,
                                                 size_t                          tokens_before,
                                                 const coding_compact_options_t* opts,
                                                 size_t*                         out_summarize_end,
                                                 bool*                           out_giant_turn_split);
bool   coding_compact_cache_is_cold(uint64_t last_activity_ms,
                                    uint64_t now_ms,
                                    bool     has_timestamp,
                                    size_t   used_tokens);
size_t coding_compact_cold_fold_threshold_tokens(size_t budget_tokens, size_t used_tokens);

#ifdef __cplusplus
}
#endif
