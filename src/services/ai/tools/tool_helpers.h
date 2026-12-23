#pragma once
#include "services/ai/tools/context.h"
#include "services/ai/tools/mask.h"
#include "services/ai/policy/risk.h"
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Validate the tool execution context (non-NULL, has DB pool, user_id > 0)
 */
bool ai_tool_ctx_valid(const ai_tool_context_t* ctx);

/**
 * @brief Construct a JSON error response (optionally with a business error code code > 0)
 */
char* ai_tool_json_error(const char* message, int code);

/**
 * @brief Serialize a JSON object and free the original object
 */
char* ai_tool_json_serialize_free(csilk_json_t* obj);

/**
 * @brief Uniformly parse pagination params page / page_size
 */
void ai_tool_parse_pagination(const csilk_json_t* args,
                              int64_t             default_size,
                              int64_t             max_size,
                              int64_t*            out_page,
                              int64_t*            out_page_size);

/**
 * @brief Resolve the final effective privacy mode of the current tool context (strict max of env / global config / request)
 */
ai_privacy_mode_t ai_tool_effective_privacy_mode(const ai_tool_context_t* ctx);

/**
 * @brief Get the server's local current date string YYYY-MM-DD
 */
void ai_tool_today_str(char* buf, size_t sz);

/**
 * @brief ASCII case-insensitive substring match
 */
int ai_tool_str_icontains(const char* haystack, const char* needle);

/**
 * @brief Uniformly issue a propose_* draft confirmation token and construct a standard card response
 */
char* ai_tool_propose_finalize(const ai_tool_context_t* ctx,
                               const char*              action_type,
                               const char*              confirm_tool_name,
                               ai_risk_level_t          risk,
                               const csilk_json_t*      proposed_args,
                               const csilk_json_t*      display_extra);

/**
 * @brief Uniformly verify and single-use consume the draft_token passed to a confirm_* tool
 * @return NULL on success; heap-allocated JSON error string on failure
 */
char* ai_tool_confirm_verify(const ai_tool_context_t* ctx,
                             const char*              confirm_tool_name,
                             const csilk_json_t*      args);

/**
 * @brief Append one string field change comparison to the diff array (skipped when unchanged)
 */
void ai_tool_diff_add(csilk_json_t* diff_arr,
                      const char*   field,
                      const char*   label,
                      const char*   before_str,
                      const char*   after_str,
                      bool          is_amount);

/**
 * @brief Append one numeric field change comparison to the diff array (skipped when delta <= 1e-6)
 */
void ai_tool_diff_add_num(csilk_json_t* diff_arr,
                          const char*   field,
                          const char*   label,
                          double        before_val,
                          double        after_val,
                          const char*   prefix,
                          int           precision,
                          bool          is_amount);

/**
 * @brief Append one summary display item to the target_details array
 */
void ai_tool_detail_add(csilk_json_t* details_arr,
                        const char*   label,
                        const char*   value,
                        bool          is_amount);

#ifdef __cplusplus
}
#endif
