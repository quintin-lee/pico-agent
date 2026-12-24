#pragma once
#include "csilk/csilk.h"
#include "csilk/drivers/ai.h"
#include "services/ai/policy/permission.h"
#include "services/ai/policy/risk.h"
#include "services/ai/tools/context.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ai_tool_s ai_tool_t;

/**
 * @brief Custom argument business-logic validation function pointer
 */
typedef int (*ai_tool_validate_fn)(const ai_tool_t*    tool,
                                   const csilk_json_t* args,
                                   char*               err_buf,
                                   size_t              err_sz);

/**
 * @brief Actual tool execution logic function pointer
 * @return heap-allocated JSON result string (caller frees)
 */
typedef char* (*ai_tool_execute_fn)(const ai_tool_t*         tool,
                                    const ai_tool_context_t* ctx,
                                    const csilk_json_t*      args);

/**
 * @struct ai_tool_s
 * @brief Unified AI tool model definition
 */
#define AI_TOOL_MAX_TOOLS 128

struct ai_tool_s {
    const char*           name;              /**< unique tool identifier name */
    const char*           description;       /**< tool functionality description */
    const char*           action_type;       /**< optional: action_type bound to a confirm_* tool */
    csilk_json_t*         parameters_schema; /**< argument JSON Schema */
    ai_permission_level_t permission;        /**< required permission level */
    ai_risk_level_t       risk;              /**< risk level */
    bool                  is_mutation;       /**< whether this is a mutating operation */
    bool                  is_coding_tool;    /**< whether this is a local/Runner Coding tool (not exposed to remote HTTP chat by default) */
    bool                  parallel_safe;     /**< whether it may execute in parallel within a batch */
    bool
        ratio_only_allowed; /**< whether it may execute in ratio_only privacy mode (default false; only tools with no sensitive side effects explicitly allow) */
    bool requires_id; /**< whether it must carry an associated resource ID, preventing the model from fabricating one */
    bool
        internal_only; /**< only for backend / card confirmation calls, not exposed as an LLM Function Calling definition (defends against HITL bypass) */
    bool
        alias_only; /**< compatibility alias: registered & dispatchable via ai_tool_find/dispatch, omitted from LLM tool schemas to save tokens */
    ai_tool_validate_fn validate; /**< business rule validation function (optional) */
    ai_tool_execute_fn  execute;  /**< execution logic function */
};

/**
 * @brief Initialize the tool registry and automatically register all built-in system tools
 */
void ai_tool_registry_init(void);

/**
 * @brief Check whether a tool requires an associated resource ID (asset/category/account)
 *
 * Built-in write-path tools (propose/confirm) are marked true. Anti-forgery purpose: action cards
 * derived from model text may contain arbitrary ids; requiring a draft_token issued by a registry-flagged
 * tool plus the original id prevents forged cards from being executed.
 *
 * @param name full tool name (MCP tools return false)
 * @return true requires an associated ID
 */
bool ai_tool_requires_id(const char* name);

/**
 * @brief Register a tool
 */
int ai_tool_register(const ai_tool_t* tool);

/**
 * @brief Unregister a tool by name
 */
int ai_tool_unregister(const char* name);

/**
 * @brief Look up a tool by name
 */
const ai_tool_t* ai_tool_find(const char* name);

/**
 * @brief Look up an internal_only confirmation tool name by action_type
 */
const char* ai_tool_find_confirm_tool_by_action(const char* action_type);

/**
 * @brief Get the list of all registered tools
 */
const ai_tool_t** ai_tool_list_all(size_t* count);

/**
 * @brief Get the csilk_ai_tool_t array definition for OpenAI Function Calling
 */
const csilk_ai_tool_t* ai_tool_get_csilk_definitions(size_t* count);

/**
 * @brief Get the csilk_ai_tool_t array definition of non-mutating (read-only) tools only.
 *        For read-only entry points such as IM bots: filters out is_mutation and internal_only tools,
 *        so the LLM can only call query tools and cannot initiate writes.
 */
const csilk_ai_tool_t* ai_tool_get_readonly_csilk_definitions(size_t* count);

/**
 * @brief Get the csilk_ai_tool_t array definition of built-in Coding tools.
 *        Only injected in local CLI/exec/app-server or cloud chats with an online Runner bound.
 */
const csilk_ai_tool_t* ai_tool_get_coding_csilk_definitions(size_t* count);

/**
 * @brief Merge the base tool set with the built-in Coding tool set (returns heap array, caller frees).
 */
csilk_ai_tool_t* ai_tool_merge_with_coding_definitions(const csilk_ai_tool_t* base,
                                                       size_t                 base_count,
                                                       size_t*                out_count);

/**
 * @brief Get a subset of csilk_ai_tool_t definitions by tool name (for controlled capability-tier whitelist).
 *        Automatically skips internal_only tools; names absent from the registry are ignored.
 * @param names     array of tool names (read count entries)
 * @param count     number of names
 * @param out       caller-provided output buffer
 * @param out_cap   output buffer capacity
 * @return number of tool definitions actually written to out
 */
size_t ai_tool_get_csilk_definitions_subset(const char* const* names,
                                            size_t             count,
                                            csilk_ai_tool_t*   out,
                                            size_t             out_cap);

#ifdef __cplusplus
}
#endif
