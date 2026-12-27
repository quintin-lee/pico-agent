#pragma once
#include "services/ai/policy/permission.h"
#include "services/ai/policy/risk.h"
#include "services/ai/policy/confirmation.h"
#include "services/ai/policy/audit.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    double single_amount_limit;      /**< single-transaction maximum amount (hard block above, default 500,000) */
    double large_amount_threshold;   /**< large-amount threshold (auto-escalates to CRITICAL risk above, default 50,000) */
    int    max_frequency_per_minute; /**< maximum call frequency per minute (default 60/min) */
    bool   enforce_confirmation;     /**< whether all mutating operations require secondary confirmation */
} ai_policy_rules_t;

typedef struct {
    bool                     allowed;               /**< whether policy allows the operation */
    bool                     requires_confirmation; /**< whether confirmation is required */
    ai_risk_level_t          risk_level;            /**< overall assessed risk level */
    ai_permission_level_t    perm_level;            /**< permission required by the tool */
    ai_confirmation_draft_t* draft;                 /**< draft object generated when confirmation is required */
    char                     reason[256];           /**< detailed reason for allowance or block */
} ai_policy_decision_t;

/**
 * @brief Get the global default policy rules
 */
ai_policy_rules_t ai_policy_get_default_rules(void);

/**
 * @brief Set custom global policy rules (for runtime tuning or tests)
 */
void ai_policy_set_rules(const ai_policy_rules_t* rules);

/**
 * @brief Reset a user's frequency counter (mainly for unit tests)
 */
void ai_policy_reset_frequency_limits(void);

/**
 * @brief Execute full security policy evaluation (Authentication -> Authorization -> Policy -> Risk -> Confirmation)
 *
 * Checks include:
 * 1. Authentication status (user_id > 0)
 * 2. Authorization (user_role vs tool permission)
 * 3. Frequency rate limit
 * 4. Amount limit & dynamic risk escalation
 * 5. Secondary confirmation requirement
 *
 * @param user_id user ID
 * @param session_id session ID
 * @param tool_name target tool name
 * @param args arguments object
 * @return ai_policy_decision_t* policy decision object (caller releases via ai_policy_decision_free)
 */
ai_policy_decision_t* ai_policy_evaluate(int64_t             user_id,
                                         int64_t             session_id,
                                         const char*         tool_name,
                                         const csilk_json_t* args,
                                         ai_risk_level_t     risk_override);

ai_policy_decision_t* ai_policy_evaluate_ex(int64_t             user_id,
                                            int64_t             session_id,
                                            const char*         tool_name,
                                            const csilk_json_t* args,
                                            ai_risk_level_t     risk_override,
                                            bool                count);

/**
 * @brief Workspace-aware evaluation: runs ai_policy_evaluate_ex, then applies the
 *        fine-grained path/command approval gates (sensitive reads, out-of-workspace
 *        writes, unresolvable shell deletes). Gates force secondary confirmation.
 *        Pass workspace_root=NULL/"" to disable the gates (non-coding callers).
 */
ai_policy_decision_t* ai_policy_evaluate_ctx(int64_t             user_id,
                                             int64_t             session_id,
                                             const char*         tool_name,
                                             const csilk_json_t* args,
                                             ai_risk_level_t     risk_override,
                                             const char*         workspace_root,
                                             bool                count);

/**
 * @brief Free a policy decision object
 */
void ai_policy_decision_free(ai_policy_decision_t* decision);

#ifdef __cplusplus
}
#endif
