#pragma once
#include "csilk/csilk.h"
#include "csilk/drivers/ai.h"
#include "common/ai_config.h"
#include "services/ai/runtime/error.h"
#include "services/ai/runtime/limits.h"
#include "services/ai/policy/permission.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/trace/trace.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* 1. User and permissions */
    int64_t               user_id;
    ai_permission_level_t perm_level;

    /* 2. Session identifier */
    int64_t session_id;
    char    session_title[128];

    /* 3. Message queue (JSON array of message objects) */
    csilk_json_t* messages;

    /* 4. Available tools */
    csilk_ai_tool_t* tools;
    size_t           tool_count;
    bool             disable_tools;

    /* 5. Model and hyperparameters */
    char   provider_id[64];
    char   model_name[128];
    double temperature;
    int    max_tokens;
    double top_p;
    bool   has_enable_thinking;
    bool   enable_thinking;
    char   reasoning_effort[16];
    char   service_tier[16];
    char   model_verbosity[16];
    char   reasoning_summary[16];
    bool   disable_stream;
    bool   has_max_retries;
    int    max_retries;
    char   prompt_cache_key[128];
    char   previous_response_id[128];
    bool   disable_prompt_cache;
    bool   disable_responses_chaining;

    /* 6. Limits, statistics and cancellation */
    ai_runtime_limits_t limits;
    ai_runtime_stats_t  stats;
    bool                auto_continue;
    bool                limits_explicit;
    volatile bool*      cancel_token;

    /* 7. Extended metadata and tracing */
    csilk_json_t* metadata;
    ai_trace_t*   trace;

    /* 8. Local / Runner Coding Agent context */
    bool                         enable_coding_tools;
    char                         workspace_root[4096];
    ai_sandbox_mode_t            sandbox_mode;
    ai_approval_policy_t         approval_policy;
    ai_approval_session_cache_t* approval_cache; /**< optional, caller-held session approval whitelist */
    char                         runner_id[64];  /**< non-empty means Coding tools execute via a remote Runner */
    char                         runner_context[16384]; /**< workspace context summary reported by the remote Runner */
    char                         extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS][4096];
    size_t                       extra_writable_dir_count;
    bool                         enable_web_search;
    bool                         plan_mode;
    int                          context_window;
    int                          auto_compact_pct;
    char                         compact_session_id[64];
    csilk_json_t*                compacted_history; /**< non-NULL when mid-turn/overflow full compact occurred */
    char                         active_plan_json[4096];
    int                          subagent_depth;
    int                          subagent_max_depth;
    char                         subagent_id[32];
    char                         subagent_auto_mode[16];
    char                         allowed_tools[512];
    char                         disallowed_tools[512];
    unsigned                     turn_execution_policy;
    bool                         execution_policy_explicit;
} ai_runtime_context_t;

void ai_runtime_context_init(ai_runtime_context_t* ctx);
void ai_runtime_context_free(ai_runtime_context_t* ctx);

/* Single source of truth for the remote/local coding-tools security gate:
 * coding tools are only available in explicit local modes, i.e. when coding
 * tools are enabled AND a workspace root or a paired runner is configured.
 * Returns true when coding tool execution must be rejected. */
bool ai_runtime_coding_tools_gate_blocked(bool                enable_coding_tools,
                                          const char*         workspace_root,
                                          const char*         runner_id);

/* Heap-allocated structured JSON error for a blocked coding-tool call
 * (owner frees); keeps the dispatcher and runtime loop rejections identical. */
char* ai_runtime_coding_tools_gate_error_json(void);

/* Compatible with the historical messages-building interface */
csilk_json_t* ai_context_build_messages(const ai_config_t*  cfg,
                                        const csilk_json_t* history_messages,
                                        const char*         user_prompt);

#ifdef __cplusplus
}
#endif
