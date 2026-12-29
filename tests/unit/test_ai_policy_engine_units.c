/**
 * @file test_ai_policy_engine_units.c
 * @brief Direct unit tests for full policy evaluation: auth, authorization, frequency, amounts, risk and confirmation.
 */
#include "services/ai/policy/permission.h"
#include "services/ai/policy/policy.h"
#include "services/ai/policy/risk.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
test_auth_and_authorization(void)
{
    ai_policy_decision_t* d =
        ai_policy_evaluate(0, 1, "read_file", NULL, AI_RISK_NO_OVERRIDE);
    assert(d != NULL);
    assert(!d->allowed);
    assert(d->perm_level == AI_PERM_READ);
    assert(d->risk_level == AI_RISK_READ_ONLY);
    assert(strstr(d->reason, "Authentication required") != NULL);
    ai_policy_decision_free(d);

    ai_permission_set_user_role(990102, AI_USER_ROLE_VIEWER);
    d = ai_policy_evaluate(990102, 1, "shell_exec", NULL, AI_RISK_NO_OVERRIDE);
    assert(d != NULL && !d->allowed);
    assert(d->perm_level == AI_PERM_WRITE);
    assert(d->risk_level == AI_RISK_HIGH);
    assert(strstr(d->reason, "Authorization denied") != NULL);
    assert(strstr(d->reason, "shell_exec") != NULL);
    ai_policy_decision_free(d);

    d = ai_policy_evaluate(990102, 1, "read_file", NULL, AI_RISK_NO_OVERRIDE);
    assert(d != NULL && d->allowed);
    assert(!d->requires_confirmation);
    assert(strstr(d->reason, "Policy check passed, risk=READ_ONLY") != NULL);
    ai_policy_decision_free(d);
    printf("[PASS] authentication and authorization checks\n");
}

static void
test_risk_confirmation_and_override(void)
{
    ai_policy_rules_t saved = ai_policy_get_default_rules();
    assert(saved.single_amount_limit == 500000.0);
    assert(saved.large_amount_threshold == 50000.0);
    assert(saved.max_frequency_per_minute == 60);
    assert(saved.enforce_confirmation);

    ai_permission_set_user_role(990101, AI_USER_ROLE_STANDARD);
    ai_policy_reset_frequency_limits();
    ai_policy_decision_t* d =
        ai_policy_evaluate(990101, 7, "shell_exec", NULL, AI_RISK_NO_OVERRIDE);
    assert(d != NULL && d->allowed);
    assert(d->risk_level == AI_RISK_HIGH);
    assert(d->requires_confirmation);
    ai_policy_decision_free(d);

    d = ai_policy_evaluate(990101, 7, "read_file", NULL, AI_RISK_CRITICAL);
    assert(d != NULL && d->allowed);
    assert(d->risk_level == AI_RISK_CRITICAL);
    assert(d->requires_confirmation);
    ai_policy_decision_free(d);

    d = ai_policy_evaluate(990101, 7, "shell_exec", NULL, AI_RISK_READ_ONLY);
    assert(d != NULL && d->allowed);
    assert(d->risk_level == AI_RISK_HIGH);
    ai_policy_decision_free(d);

    csilk_json_t* args = csilk_json_parse("{\"amount\":50000}");
    d = ai_policy_evaluate(990101, 7, "confirm_pay", args, AI_RISK_NO_OVERRIDE);
    assert(d != NULL && d->allowed);
    assert(d->risk_level == AI_RISK_CRITICAL);
    assert(d->requires_confirmation);
    ai_policy_decision_free(d);

    ai_policy_rules_t rules = saved;
    rules.enforce_confirmation = false;
    rules.max_frequency_per_minute = 0;
    rules.large_amount_threshold = 100000;
    ai_policy_set_rules(&rules);
    d = ai_policy_evaluate(990101, 7, "confirm_pay", args, AI_RISK_NO_OVERRIDE);
    assert(d != NULL && d->allowed);
    assert(d->risk_level == AI_RISK_CRITICAL);
    assert(!d->requires_confirmation);
    ai_policy_decision_free(d);

    rules.single_amount_limit = 1000.0;
    ai_policy_set_rules(&rules);
    csilk_json_t* big = csilk_json_parse("{\"amount\":2000}");
    d = ai_policy_evaluate(990101, 7, "confirm_pay", big, AI_RISK_NO_OVERRIDE);
    assert(d != NULL && !d->allowed);
    assert(!d->requires_confirmation);
    assert(strstr(d->reason, "Amount limit exceeded") != NULL);
    assert(strstr(d->reason, "2000.00") != NULL);
    assert(strstr(d->reason, "1000.00") != NULL);
    ai_policy_decision_free(d);

    ai_policy_set_rules(NULL);
    ai_policy_rules_t still = ai_policy_get_default_rules();
    assert(still.single_amount_limit == 1000.0);

    ai_policy_set_rules(&saved);
    ai_policy_reset_frequency_limits();
    csilk_json_free(args);
    csilk_json_free(big);
    ai_policy_decision_free(NULL);
    printf("[PASS] risk escalation, upward-only override, amount hard limit and confirmation toggle\n");
}

static void
test_frequency_limit_counting(void)
{
    ai_policy_rules_t saved = ai_policy_get_default_rules();
    ai_policy_rules_t rules = saved;
    rules.max_frequency_per_minute = 1;
    ai_policy_set_rules(&rules);
    ai_policy_reset_frequency_limits();
    ai_permission_set_user_role(990103, AI_USER_ROLE_STANDARD);

    ai_policy_decision_t* d1 =
        ai_policy_evaluate_ex(990103, 1, "read_file", NULL, AI_RISK_NO_OVERRIDE, false);
    ai_policy_decision_t* d2 =
        ai_policy_evaluate_ex(990103, 1, "read_file", NULL, AI_RISK_NO_OVERRIDE, false);
    assert(d1 && d1->allowed);
    assert(d2 && d2->allowed);
    ai_policy_decision_free(d1);
    ai_policy_decision_free(d2);

    d1 = ai_policy_evaluate_ex(990103, 1, "read_file", NULL, AI_RISK_NO_OVERRIDE, true);
    d2 = ai_policy_evaluate_ex(990103, 1, "read_file", NULL, AI_RISK_NO_OVERRIDE, true);
    assert(d1 && d1->allowed);
    assert(d2 && !d2->allowed);
    assert(strstr(d2->reason, "Frequency limit exceeded") != NULL);
    assert(strstr(d2->reason, "maximum 1 calls per minute") != NULL);
    ai_policy_decision_free(d1);
    ai_policy_decision_free(d2);

    ai_policy_reset_frequency_limits();
    d1 = ai_policy_evaluate_ex(990103, 1, "read_file", NULL, AI_RISK_NO_OVERRIDE, true);
    assert(d1 && d1->allowed);
    ai_policy_decision_free(d1);

    ai_policy_set_rules(&saved);
    ai_policy_reset_frequency_limits();
    printf("[PASS] frequency limit counting and read-only count=false gate\n");
}

int
main(void)
{
    test_auth_and_authorization();
    test_risk_confirmation_and_override();
    test_frequency_limit_counting();
    printf("ALL ai-policy-engine tests PASSED\n");
    return 0;
}
