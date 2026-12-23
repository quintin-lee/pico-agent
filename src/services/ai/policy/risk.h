#pragma once
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @enum ai_risk_level_t
 * @brief AI operation security risk level definitions
 */
typedef enum {
    AI_RISK_READ_ONLY = 0, /**< pure read-only query */
    AI_RISK_LOW = 1,       /**< low-risk auxiliary (e.g. server time, report formatting) */
    AI_RISK_MEDIUM = 2,    /**< medium-risk operation (e.g. creating a write-operation draft) */
    AI_RISK_HIGH = 3,      /**< high-risk operation (e.g. executing a write operation, file changes) */
    AI_RISK_CRITICAL = 4,  /**< critical-risk operation (e.g. destructive system operations) */
    /* Sentinel value (not a real level): passed to ai_policy_evaluate to mean 'do not override,
       keep ai_risk_assess's name-pattern default risk'. Uses -1 to avoid confusion with real
       levels (0-4); this value is never passed to ai_risk_level_from_string. */
    AI_RISK_NO_OVERRIDE = -1
} ai_risk_level_t;

/**
 * @brief Convert a risk level to a readable string
 */
const char* ai_risk_level_to_string(ai_risk_level_t level);

/**
 * @brief Parse a risk level from a string
 */
ai_risk_level_t ai_risk_level_from_string(const char* str);

/**
 * @brief Extract the maximum single amount and cumulative amount from tool call arguments
 *
 * Checks amount, total_amount, transfer_amount, value, cost, fee,
 * price * quantity as well as individual items and sums in batch actions arrays.
 *
 * @param args tool call arguments JSON object (may be NULL)
 * @param[out] out_max_amount returns the largest observed single/field amount (non-negative finite, may be NULL)
 * @param[out] out_total_amount returns the primary amount or batch cumulative amount (non-negative finite, may be NULL)
 */
void
ai_risk_extract_amounts(const csilk_json_t* args, double* out_max_amount, double* out_total_amount);

/**
 * @brief Dynamically assess the risk level of a specific tool call and its arguments
 *
 * @param tool_name tool name
 * @param args parsed arguments object (may dynamically escalate risk based on amounts, etc.)
 * @return assessed risk level
 */
ai_risk_level_t ai_risk_assess(const char* tool_name, const csilk_json_t* args);

#ifdef __cplusplus
}
#endif
