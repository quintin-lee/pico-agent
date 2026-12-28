#pragma once
#include "services/ai/runtime/error.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int     max_iterations; /**< maximum loop turns (default 10) */
    int     max_segments;   /**< maximum segments per turn when auto-continue enabled (default 1) */
    int64_t timeout_ms;     /**< maximum execution time in milliseconds (0 means unlimited) */
    int     token_budget;   /**< maximum cumulative token budget (0 means unlimited) */
    int     tool_budget;    /**< maximum cumulative tool executions (0 means unlimited) */
    double  cost_budget;    /**< maximum cumulative cost budget (0 means unlimited) */
    /* Outbound image budget (JeikCode image_budget port): high-water red lines
     * for base64 data-URL images accumulated in history. 0 = unlimited (the
     * default, zero-rewrite). On breach the OUTBOUND copy is trimmed to the
     * 50% low-water mark oldest-first; persisted history is untouched. */
    size_t max_history_images; /**< high-water image count in the request (0 = unlimited) */
    size_t max_history_image_mb; /**< high-water decoded megabytes (0 = unlimited) */
} ai_runtime_limits_t;

typedef struct {
    int     iterations_done;    /**< number of completed turns */
    int     prompt_tokens;      /**< cumulative input tokens */
    int     last_prompt_tokens; /**< input tokens of the most recent API call (for real context watermark) */
    int     cached_tokens;      /**< cumulative cache-hit input tokens */
    int     last_cached_tokens; /**< cache-hit tokens of the most recent API call */
    int     completion_tokens;  /**< cumulative output tokens */
    int     reasoning_tokens;   /**< cumulative reasoning tokens */
    int     total_tokens;       /**< cumulative total tokens */
    int     tool_calls_count;   /**< cumulative tool call count */
    int     segments_used;      /**< number of segments executed in this turn */
    int     estimated_fallback_calls; /**< number of calls where usage was missing and estimation fallback was used */
    double  total_cost;         /**< cumulative estimated cost (USD) */
    int64_t elapsed_ms;         /**< cumulative elapsed time (ms) */
    /** finish reason: "stop" normal reply / "budget" converged after budget exhaustion / "cancelled" client interrupt */
    char    finish_reason[24];
    char    budget_reason[24];     /**< "", "max_turns", "max_segments", "timeout", "token_budget", "cost_budget", "tool_budget" */
    char    last_response_id[128]; /**< most recent Responses API response.id */
} ai_runtime_stats_t;

typedef enum {
    AI_RUNTIME_LIMIT_STOP_NONE = 0,
    AI_RUNTIME_LIMIT_STOP_CANCELLED,
    AI_RUNTIME_LIMIT_STOP_MAX_ITERATIONS,
    AI_RUNTIME_LIMIT_STOP_TIMEOUT,
    AI_RUNTIME_LIMIT_STOP_TOKEN_BUDGET,
    AI_RUNTIME_LIMIT_STOP_COST_BUDGET,
    AI_RUNTIME_LIMIT_STOP_TOOL_BUDGET,
} ai_runtime_limit_stop_t;

ai_runtime_limits_t ai_runtime_limits_default(void);

bool ai_runtime_limits_check_pre_turn_ex(const ai_runtime_limits_t* limits,
                                         const ai_runtime_stats_t*  stats,
                                         int                        local_iterations,
                                         const volatile bool*       cancel_token,
                                         int64_t                    current_elapsed_ms,
                                         ai_runtime_status_t*       out_status,
                                         ai_runtime_limit_stop_t*   out_stop);

bool ai_runtime_limits_check_pre_turn(const ai_runtime_limits_t* limits,
                                      const ai_runtime_stats_t*  stats,
                                      const volatile bool*       cancel_token,
                                      int64_t                    current_elapsed_ms,
                                      ai_runtime_status_t*       out_status);

bool ai_runtime_limits_check_tool_budget(const ai_runtime_limits_t* limits,
                                         const ai_runtime_stats_t*  stats,
                                         int                        requested_tools,
                                         ai_runtime_status_t*       out_status);

void ai_runtime_limits_record_tokens(ai_runtime_stats_t* stats,
                                     int                 prompt_tokens,
                                     int                 completion_tokens,
                                     double              cost);

void ai_runtime_limits_record_tokens_ex(ai_runtime_stats_t* stats,
                                        int                 prompt_tokens,
                                        int                 cached_tokens,
                                        int                 completion_tokens,
                                        int                 reasoning_tokens,
                                        double              cost);

void ai_runtime_limits_record_subagent_tokens(ai_runtime_stats_t* stats,
                                              int                 prompt_tokens,
                                              int                 completion_tokens,
                                              double              cost);

void ai_runtime_limits_record_subagent_tokens_ex(ai_runtime_stats_t* stats,
                                                 int                 prompt_tokens,
                                                 int                 cached_tokens,
                                                 int                 completion_tokens,
                                                 int                 reasoning_tokens,
                                                 double              cost);

void ai_runtime_limits_record_tool_call(ai_runtime_stats_t* stats, int count);

#ifdef __cplusplus
}
#endif
