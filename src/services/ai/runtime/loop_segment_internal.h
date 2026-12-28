/**
 * @file loop_segment_internal.h
 * @brief Internal segment state, outcomes, and cross-file declarations for auto-continuation.
 */
#pragma once

#include "services/ai/runtime/loop_internal.h"

#include <time.h>

typedef struct {
    int      full_compacts_done;
    int      mid_turn_micro_done; /* mid-turn Tier-1 stub passes already run this segment */
    int      precompute_kicked;   /* background pre-compaction already kicked this segment */
    int      empty_recoveries;
    uint64_t last_err_sig;
    int      consecutive_same_err;
    int      consecutive_all_err_turns;
    int      doom_nudges;
    int      consecutive_readonly_turns;
    int      explore_nudges;
    int      consecutive_patch_fails;
    int      patch_fail_nudges;
    int      env_blocker_hits;
    int      env_nudges;
    bool     budget_warned;
    int      budget_soft_fired;  /* pressure-zone soft notices fired this segment */
    bool     budget_final_fired; /* last-round hard landing notice fired          */
    uint64_t seen_hashes[LOOP_DUP_CALL_SLOTS];
    size_t   seen_count;
} loop_segment_state_t;

typedef enum {
    LOOP_SEG_FINAL_TEXT = 0, /* normal stop */
    LOOP_SEG_SEGMENT_LIMIT,  /* local max_turns reached without final text */
    LOOP_SEG_CANCELLED,
    LOOP_SEG_MODEL_ERROR,
    LOOP_SEG_BUDGET,         /* global budget exhausted: timeout/token/cost/tool */
    LOOP_SEG_ERROR,          /* other terminal errors (e.g. OOM append) */
} loop_segment_outcome_t;

/* -------------------------------------------------------------------------- */
/* Budget pressure notices (JeikCode RoundBudgetHook port)                    */
/* -------------------------------------------------------------------------- */

typedef enum {
    LOOP_BUDGET_NOTICE_NONE = 0,
    LOOP_BUDGET_NOTICE_ONE_SHOT, /* one-shot "N turns left" near cap/6        */
    LOOP_BUDGET_NOTICE_SOFT,     /* pressure-zone "commit your work" reminder */
    LOOP_BUDGET_NOTICE_FINAL     /* last-turn hard landing notice             */
} loop_budget_notice_kind_t;

/**
 * @brief Plan (and render) the budget pressure notice for one completed turn.
 *
 * Pure decision seam (unit-testable without a model loop): mutates `seg`
 * counters (budget_warned / budget_soft_fired) and writes the rendered notice
 * text into `out` when a notice is due. Returns the notice kind.
 *
 * @param segment_cap total turns allowed in this segment (>= 6 to arm)
 * @param next_local  turns completed so far in this segment (1-based)
 */
loop_budget_notice_kind_t loop_budget_plan_notice(int                       segment_cap,
                                                  int                       next_local,
                                                  loop_segment_state_t*     seg,
                                                  char*                     out,
                                                  size_t                    cap);

typedef struct {
    loop_segment_outcome_t  outcome;
    ai_runtime_limit_stop_t stop;
    bool                    model_call_failed;
    int                     local_iterations;
} loop_segment_result_t;

int64_t loop_segment_elapsed_ms(const struct timespec* start_ts);

void loop_segment_state_init(loop_segment_state_t* seg);

void loop_segment_maybe_compact_mid_turn(ai_runtime_context_t*         ctx,
                                         loop_exec_env_t*              env,
                                         loop_segment_state_t*         seg,
                                         const ai_runtime_callbacks_t* cbs,
                                         void*                         user_data);

void loop_segment_handle_post_tool_nudges(ai_runtime_context_t* ctx,
                                          loop_exec_env_t*      env,
                                          loop_segment_state_t* seg,
                                          size_t                asst_idx,
                                          size_t                n_calls,
                                          size_t                mc_before);

ai_runtime_limit_stop_t loop_segment_classify_budget(const ai_runtime_limits_t* limits,
                                                     const ai_runtime_stats_t*  stats,
                                                     int64_t                    elapsed_ms);

loop_segment_result_t loop_run_segment(csilk_db_pool_t*              pool,
                                       ai_runtime_context_t*         ctx,
                                       loop_exec_env_t*              env,
                                       const ai_runtime_callbacks_t* cbs,
                                       void*                         user_data,
                                       loop_stream_bridge_t*         bridge,
                                       csilk_json_t*                 tc_record,
                                       loop_segment_state_t*         seg,
                                       int                           segment_start_iterations,
                                       int                           segment_cap,
                                       const struct timespec*        start_ts,
                                       ai_runtime_status_t*          out_status);

ai_runtime_status_t loop_run_segments(csilk_db_pool_t*              pool,
                                      ai_runtime_context_t*         ctx,
                                      loop_exec_env_t*              env,
                                      const ai_runtime_callbacks_t* cbs,
                                      void*                         user_data,
                                      loop_stream_bridge_t*         bridge,
                                      csilk_json_t*                 tc_record,
                                      const struct timespec*        start_ts,
                                      bool*                         out_text_produced,
                                      ai_runtime_status_t*          out_status);
