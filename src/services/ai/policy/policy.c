#include "services/ai/policy/policy.h"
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

/* 全局 AI 频次限流实例：覆盖所有 AI 工具调用（loop 外层评估计数，
   dispatcher / mcp_bridge 二道门只读）。上限来自 s_rules 运行时可变；
   与 MCP 专属限频（mcp_bridge.c 的另一实例）计数互相独立，勿合并。
   LRU 组件实现见 services/ai/policy/rate_limit.h 职责边界注释。 */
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
ai_policy_evaluate_ex(int64_t             user_id,
                      int64_t             session_id,
                      const char*         tool_name,
                      const csilk_json_t* args,
                      ai_risk_level_t     risk_override,
                      bool                count)
{
    (void)session_id;
    ai_policy_decision_t* dec = (ai_policy_decision_t*)calloc(1, sizeof(ai_policy_decision_t));
    if (!dec) {
        return NULL;
    }

    dec->perm_level = ai_permission_get_level(tool_name);
    dec->risk_level = ai_risk_assess(tool_name, args);
    /* 调用方（如 MCP bridge）若持有权威的缓存风险，可传入覆盖值；
       安全单调性：仅允许向上提升风险，禁止向下覆盖 ai_risk_assess 评估结果。 */
    if (risk_override != AI_RISK_NO_OVERRIDE && risk_override >= AI_RISK_READ_ONLY &&
        risk_override <= AI_RISK_CRITICAL && risk_override > dec->risk_level) {
        dec->risk_level = risk_override;
    }
    /* 1. 认证检验 (Authentication) */
    if (user_id <= 0) {
        dec->allowed = false;
        snprintf(dec->reason,
                 sizeof(dec->reason),
                 "Authentication required: invalid or unauthenticated user");
        return dec;
    }

    /* 2. 授权权限检验 (Authorization & User Permission) */
    if (!ai_permission_check(user_id, dec->perm_level)) {
        dec->allowed = false;
        snprintf(dec->reason,
                 sizeof(dec->reason),
                 "Authorization denied: user role insufficient for %s",
                 tool_name ? tool_name : "operation");
        return dec;
    }

    /* 3. 频次限流检验 (Frequency Limit)
     *
     * 计数与检查分离：`count = true` 才记一次调用。loop.c 执行前的评估计入
     * （count=true）；dispatcher/mcp_bridge 的二道门评估只读（count=false）——
     * 旧实现每次调用被计两次，60/分名义上限实际只有 30。 */
    pthread_mutex_lock(&s_policy_lock);
    int    max_freq = s_rules.max_frequency_per_minute;
    double single_limit = s_rules.single_amount_limit;
    double large_threshold = s_rules.large_amount_threshold;
    bool   enforce_confirm = s_rules.enforce_confirmation;
    if (!s_global_rate_limit) {
        s_global_rate_limit = ai_rate_limit_new(); /* 首次使用惰性构造（s_policy_lock 保护） */
    }
    bool freq_ok =
        s_global_rate_limit ? ai_rate_limit_check(s_global_rate_limit, user_id, max_freq, count)
                            : true; /* OOM：保守放行，不放大拒绝 */
    pthread_mutex_unlock(&s_policy_lock);

    if (!freq_ok) {
        dec->allowed = false;
        snprintf(dec->reason,
                 sizeof(dec->reason),
                 "Frequency limit exceeded: maximum %d calls per minute allowed",
                 max_freq);
        return dec;
    }

    /* 4. 金额风控与动态风险升级 (Amount Limit & Risk Escalation) */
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

    /* 5. 确认要求评估 (Confirmation Requirement) */
    if (enforce_confirm && (dec->risk_level >= AI_RISK_MEDIUM)) {
        dec->requires_confirmation = true;
    }

    return dec;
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
