#include "services/ai/policy/policy.h"
#include "services/ai/policy/path_gate.h"
#include "services/ai/policy/rate_limit.h"
#include "common/db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

static ai_policy_rules_t s_rules = {
    .single_amount_limit = 500000.0,
    .large_amount_threshold = 50000.0,
    .max_frequency_per_minute = 60,
    .enforce_confirmation = true,
};

/* Global AI frequency limiter instance: covers all AI tool calls (counted in the outer loop evaluation,
   dispatcher / mcp_bridge second gate is read-only). Limit comes from s_rules runtime-mutable value;
   counts are independent of the MCP-specific limiter (another instance in mcp_bridge.c) - do not merge.
   See services/ai/policy/rate_limit.h for the LRU component's responsibility boundary comments. */
static ai_rate_limit_t* s_global_rate_limit = NULL;
static pthread_mutex_t  s_policy_lock = PTHREAD_MUTEX_INITIALIZER;

ai_policy_rules_t
ai_policy_get_default_rules(void)
{
    pthread_mutex_lock(&s_policy_lock);
    ai_policy_rules_t r = s_rules;
    pthread_mutex_unlock(&s_policy_lock);
    return r;
}

void
ai_policy_set_rules(const ai_policy_rules_t* rules)
{
    if (!rules) {
        return;
    }
    pthread_mutex_lock(&s_policy_lock);
    s_rules = *rules;
    pthread_mutex_unlock(&s_policy_lock);
}

void
ai_policy_reset_frequency_limits(void)
{
    ai_rate_limit_reset(s_global_rate_limit);
}

ai_policy_decision_t*
ai_policy_evaluate(int64_t             user_id,
                   int64_t             session_id,
                   const char*         tool_name,
                   const csilk_json_t* args,
                   ai_risk_level_t     risk_override)
{
    return ai_policy_evaluate_ex(user_id, session_id, tool_name, args, risk_override, true);
}

ai_policy_decision_t*
ai_policy_evaluate_ctx(int64_t             user_id,
                       int64_t             session_id,
                       const char*         tool_name,
                       const csilk_json_t* args,
                       ai_risk_level_t     risk_override,
                       const char*         workspace_root,
                       bool                count)
{
    (void)session_id;
    ai_policy_decision_t* dec = (ai_policy_decision_t*)calloc(1, sizeof(ai_policy_decision_t));
    if (!dec) {
        return NULL;
    }

    dec->perm_level = ai_permission_get_level(tool_name);
    dec->risk_level = ai_risk_assess(tool_name, args);
    /* Callers (e.g. MCP bridge) holding an authoritative cached risk may pass an override;
       safety monotonicity: only upward risk escalation is allowed, never downward override of ai_risk_assess results. */
    if (risk_override != AI_RISK_NO_OVERRIDE && risk_override >= AI_RISK_READ_ONLY &&
        risk_override <= AI_RISK_CRITICAL && risk_override > dec->risk_level) {
        dec->risk_level = risk_override;
    }
    /* 1. Authentication check (Authentication) */
    if (user_id <= 0) {
        dec->allowed = false;
        snprintf(dec->reason,
                 sizeof(dec->reason),
                 "Authentication required: invalid or unauthenticated user");
        return dec;
    }

    /* 2. Authorization & user permission check (Authorization & User Permission) */
    if (!ai_permission_check(user_id, dec->perm_level)) {
        dec->allowed = false;
        snprintf(dec->reason,
                 sizeof(dec->reason),
                 "Authorization denied: user role insufficient for %s",
                 tool_name ? tool_name : "operation");
        return dec;
    }

    /* 3. Frequency limit check (Frequency Limit)
     *
     * Counting and checking are separate: only `count = true` records a call. The pre-loop.c
     * evaluation counts (count=true); dispatcher/mcp_bridge second-gate evaluations are read-only
     * (count=false) - the old implementation counted each call twice, halving the nominal 60/min limit to 30. */
    pthread_mutex_lock(&s_policy_lock);
    int    max_freq = s_rules.max_frequency_per_minute;
    double single_limit = s_rules.single_amount_limit;
    double large_threshold = s_rules.large_amount_threshold;
    bool   enforce_confirm = s_rules.enforce_confirmation;
    if (!s_global_rate_limit) {
        s_global_rate_limit = ai_rate_limit_new(); /* Lazy construction on first use (protected by s_policy_lock) */
    }
    bool freq_ok =
        s_global_rate_limit ? ai_rate_limit_check(s_global_rate_limit, user_id, max_freq, count)
                            : true; /* OOM: conservatively allow, do not amplify denials */
    pthread_mutex_unlock(&s_policy_lock);

    if (!freq_ok) {
        dec->allowed = false;
        snprintf(dec->reason,
                 sizeof(dec->reason),
                 "Frequency limit exceeded: maximum %d calls per minute allowed",
                 max_freq);
        return dec;
    }

    /* 4. Amount limit & dynamic risk escalation (Amount Limit & Risk Escalation) */
    if (args) {
        double max_amount = 0.0;
        double total_amount = 0.0;
        ai_risk_extract_amounts(args, &max_amount, &total_amount);
        double amount = total_amount > max_amount ? total_amount : max_amount;
        if (amount > 0.0) {
            if (single_limit > 0.0 && amount > single_limit) {
                dec->allowed = false;
                snprintf(dec->reason,
                         sizeof(dec->reason),
                         "Amount limit exceeded: transaction amount %.2f exceeds maximum single "
                         "limit %.2f",
                         amount,
                         single_limit);
                return dec;
            }
            if (large_threshold > 0.0 && amount >= large_threshold) {
                dec->risk_level = AI_RISK_CRITICAL;
            }
        }
    }

    dec->allowed = true;
    snprintf(dec->reason,
             sizeof(dec->reason),
             "Policy check passed, risk=%s",
             ai_risk_level_to_string(dec->risk_level));

    /* 5a. Path/command approval gates (P1-3): sensitive reads, out-of-workspace
     *     writes, and unresolvable shell deletes force confirmation regardless of
     *     the enforce_confirmation rule. Complements (never weakens) the sandbox. */
    if (workspace_root && workspace_root[0] && dec->allowed) {
        ai_path_gate_result_t g = ai_path_gate_assess(workspace_root, tool_name, args);
        if (g.force_confirmation) {
            if (g.risk > dec->risk_level) {
                dec->risk_level = g.risk;
            }
            dec->requires_confirmation = true;
            if (g.reason[0]) {
                /* Gate reason is the actionable one; keep it within the field. */
                snprintf(dec->reason, sizeof(dec->reason), "%s", g.reason);
            }
        }
    }

    /* 5. Confirmation requirement evaluation (Confirmation Requirement) */
    if (enforce_confirm && (dec->risk_level >= AI_RISK_MEDIUM)) {
        dec->requires_confirmation = true;
    }

    return dec;
}

ai_policy_decision_t*
ai_policy_evaluate_ex(int64_t             user_id,
                      int64_t             session_id,
                      const char*         tool_name,
                      const csilk_json_t* args,
                      ai_risk_level_t     risk_override,
                      bool                count)
{
    return ai_policy_evaluate_ctx(user_id, session_id, tool_name, args, risk_override, NULL, count);
}

void
ai_policy_decision_free(ai_policy_decision_t* decision)
{
    if (!decision) {
        return;
    }
    if (decision->draft) {
        ai_confirmation_draft_free(decision->draft);
    }
    free(decision);
}
