/**
 * @file test_ai_policy_risk_audit_units.c
 * @brief Direct unit tests for risk assessment, rate limiting and audit trail ring.
 */
#include "services/ai/policy/audit.h"
#include "services/ai/policy/rate_limit.h"
#include "services/ai/policy/risk.h"
#include "csilk/csilk.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_risk_levels(void)
{
    assert(strcmp(ai_risk_level_to_string(AI_RISK_READ_ONLY), "READ_ONLY") == 0);
    assert(strcmp(ai_risk_level_to_string(AI_RISK_LOW), "LOW") == 0);
    assert(strcmp(ai_risk_level_to_string(AI_RISK_MEDIUM), "MEDIUM") == 0);
    assert(strcmp(ai_risk_level_to_string(AI_RISK_HIGH), "HIGH") == 0);
    assert(strcmp(ai_risk_level_to_string(AI_RISK_CRITICAL), "CRITICAL") == 0);
    assert(strcmp(ai_risk_level_to_string((ai_risk_level_t)99), "UNKNOWN") == 0);

    assert(ai_risk_level_from_string("read_only") == AI_RISK_READ_ONLY);
    assert(ai_risk_level_from_string("READ_ONLY") == AI_RISK_READ_ONLY);
    assert(ai_risk_level_from_string("low") == AI_RISK_LOW);
    assert(ai_risk_level_from_string("medium") == AI_RISK_MEDIUM);
    assert(ai_risk_level_from_string("Medium") == AI_RISK_LOW);
    assert(ai_risk_level_from_string("HIGH") == AI_RISK_HIGH);
    assert(ai_risk_level_from_string("critical") == AI_RISK_CRITICAL);
    assert(ai_risk_level_from_string(NULL) == AI_RISK_LOW);
    assert(ai_risk_level_from_string("") == AI_RISK_LOW);
    assert(ai_risk_level_from_string("bogus") == AI_RISK_LOW);
    printf("[PASS] risk level string conversion\n");
}

static void
test_risk_extract_amounts(void)
{
    double mx = 99.0, total = 99.0;
    ai_risk_extract_amounts(NULL, &mx, &total);
    assert(mx == 0.0 && total == 0.0);

    csilk_json_t* arr = csilk_json_parse("[1,2,3]");
    mx = total = 99.0;
    ai_risk_extract_amounts(arr, &mx, &total);
    assert(mx == 0.0 && total == 0.0);
    csilk_json_free(arr);

    csilk_json_t* args = csilk_json_parse("{\"amount\":-123.5,\"cost\":20}");
    ai_risk_extract_amounts(args, &mx, &total);
    assert(fabs(mx - 123.5) < 1e-9);
    assert(fabs(total - 123.5) < 1e-9);
    csilk_json_free(args);

    args = csilk_json_parse("{\"price\":10,\"quantity\":3,\"value\":25}");
    ai_risk_extract_amounts(args, &mx, &total);
    assert(fabs(mx - 30.0) < 1e-9 && fabs(total - 30.0) < 1e-9);
    csilk_json_free(args);

    args = csilk_json_parse(
        "{\"amount\":100,\"actions\":["
        "{\"arguments\":{\"fee\":50}},"
        "{\"args\":{\"amount\":200}},"
        "{\"value\":75}]}");
    ai_risk_extract_amounts(args, &mx, &total);
    assert(fabs(mx - 200.0) < 1e-9);
    assert(fabs(total - 325.0) < 1e-9);
    csilk_json_free(args);

    csilk_json_t* big = csilk_json_object();
    csilk_json_add_number(big, "price", 1e308);
    csilk_json_add_number(big, "quantity", 1e308);
    ai_risk_extract_amounts(big, &mx, &total);
    assert(fabs(mx - 1e18) < 1.0);
    assert(fabs(total - 1e18) < 1.0);
    csilk_json_free(big);
    printf("[PASS] risk amount extraction max/total/notional/batch\n");
}

static void
test_risk_assess(void)
{
    assert(ai_risk_assess(NULL, NULL) == AI_RISK_READ_ONLY);
    assert(ai_risk_assess("", NULL) == AI_RISK_READ_ONLY);
    assert(ai_risk_assess("read_file", NULL) == AI_RISK_READ_ONLY);
    assert(ai_risk_assess("apply_patch", NULL) == AI_RISK_MEDIUM);
    assert(ai_risk_assess("shell_stop", NULL) == AI_RISK_MEDIUM);
    assert(ai_risk_assess("shell_exec", NULL) == AI_RISK_HIGH);
    assert(ai_risk_assess("run_checks", NULL) == AI_RISK_HIGH);
    assert(ai_risk_assess("reset_account", NULL) == AI_RISK_CRITICAL);
    assert(ai_risk_assess("clear_all_data", NULL) == AI_RISK_CRITICAL);
    assert(ai_risk_assess("calculate_loan", NULL) == AI_RISK_LOW);
    assert(ai_risk_assess("web_search", NULL) == AI_RISK_LOW);
    assert(ai_risk_assess("get_balance", NULL) == AI_RISK_READ_ONLY);
    assert(ai_risk_assess("query_orders", NULL) == AI_RISK_READ_ONLY);
    assert(ai_risk_assess("list_users", NULL) == AI_RISK_READ_ONLY);
    assert(ai_risk_assess("unknown_tool", NULL) == AI_RISK_LOW);

    csilk_json_t* small = csilk_json_parse("{\"amount\":1000}");
    csilk_json_t* large = csilk_json_parse("{\"amount\":50000}");
    assert(ai_risk_assess("confirm_pay", small) == AI_RISK_HIGH);
    assert(ai_risk_assess("confirm_pay", large) == AI_RISK_CRITICAL);
    assert(ai_risk_assess("propose_transfer", small) == AI_RISK_MEDIUM);
    assert(ai_risk_assess("propose_transfer", large) == AI_RISK_HIGH);
    assert(ai_risk_assess("draft_transfer", small) == AI_RISK_MEDIUM);
    assert(ai_risk_assess("draft_transfer", large) == AI_RISK_HIGH);
    csilk_json_free(small);
    csilk_json_free(large);
    printf("[PASS] risk assessment tool categories and amount escalation\n");
}

static void
test_rate_limit(void)
{
    assert(ai_rate_limit_check(NULL, 1, 5, true));
    ai_rate_limit_free(NULL);
    ai_rate_limit_t* rl = ai_rate_limit_new();
    assert(rl != NULL);
    assert(ai_rate_limit_check(rl, 0, 3, true));
    assert(ai_rate_limit_check(rl, 1, 0, true));

    assert(ai_rate_limit_check(rl, 1, 3, true));
    assert(ai_rate_limit_check(rl, 1, 3, true));
    assert(ai_rate_limit_check(rl, 1, 3, true));
    assert(!ai_rate_limit_check(rl, 1, 3, true));
    assert(!ai_rate_limit_check(rl, 1, 3, false));
    assert(ai_rate_limit_check(rl, 2, 3, true));

    ai_rate_limit_reset(rl);
    assert(ai_rate_limit_check(rl, 3, 1, false));
    assert(ai_rate_limit_check(rl, 3, 1, false));
    assert(ai_rate_limit_check(rl, 3, 1, true));
    assert(!ai_rate_limit_check(rl, 3, 1, true));

    ai_rate_limit_reset(rl);
    for (uint64_t u = 1; u <= 256; ++u) {
        assert(ai_rate_limit_check(rl, (int64_t)u, 1, true));
    }
    assert(!ai_rate_limit_check(rl, 1, 1, true));
    assert(ai_rate_limit_check(rl, 257, 1, true));
    assert(ai_rate_limit_check(rl, 1, 1, true));
    ai_rate_limit_free(rl);
    printf("[PASS] rate limit counting, reset, readonly count and table eviction\n");
}

static void
test_audit(void)
{
    ai_audit_clear();
    size_t count = 99;
    const ai_audit_record_t* recent = ai_audit_get_recent(&count);
    assert(recent != NULL && count == 0);
    assert(ai_audit_get_recent(NULL) != NULL);
    ai_audit_log(NULL);
    ai_audit_get_recent(&count);
    assert(count == 0);

    ai_audit_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.stage = AI_AUDIT_STAGE_EXECUTION;
    rec.actor_id = 7;
    rec.session_id = 9;
    strcpy(rec.tool, "shell_exec");
    strcpy(rec.arguments_hash, "abc");
    rec.risk = AI_RISK_HIGH;
    rec.success = true;
    strcpy(rec.error_message, "err token text");
    strcpy(rec.result_summary, "normal summary");
    ai_audit_log(&rec);
    recent = ai_audit_get_recent(&count);
    assert(count == 1);
    assert(recent[0].stage == AI_AUDIT_STAGE_EXECUTION);
    assert(recent[0].actor_id == 7 && recent[0].session_id == 9);
    assert(strcmp(recent[0].tool, "shell_exec") == 0);
    assert(strcmp(recent[0].arguments_hash, "abc") == 0);
    assert(recent[0].risk == AI_RISK_HIGH && recent[0].success);
    assert(recent[0].timestamp > 0);
    assert(strcmp(recent[0].result_summary, "normal summary") == 0);
    assert(strcmp(recent[0].error_message, "err token text") == 0);

    const char* secrets[] = {"issued token abc", "contains secret", "mf_v2.data", "mf_batch_v1.data"};
    for (size_t i = 0; i < sizeof(secrets) / sizeof(secrets[0]); ++i) {
        memset(&rec, 0, sizeof(rec));
        strcpy(rec.tool, "tool");
        rec.timestamp = 12345;
        strcpy(rec.result_summary, secrets[i]);
        ai_audit_log(&rec);
    }
    recent = ai_audit_get_recent(&count);
    assert(count == 5);
    for (size_t i = 1; i < 5; ++i) {
        assert(strcmp(recent[i].result_summary, "[REDACTED_SECRET]") == 0);
        assert(recent[i].timestamp == 12345);
    }

    ai_audit_clear();
    for (size_t i = 0; i <= 512; ++i) {
        memset(&rec, 0, sizeof(rec));
        snprintf(rec.tool, sizeof(rec.tool), "t%zu", i);
        ai_audit_log(&rec);
    }
    recent = ai_audit_get_recent(&count);
    assert(count == 512);
    assert(strcmp(recent[0].tool, "t1") == 0);
    assert(strcmp(recent[511].tool, "t512") == 0);
    ai_audit_clear();
    recent = ai_audit_get_recent(&count);
    assert(count == 0);
    printf("[PASS] audit copy, timestamp, secret redaction, ordering and 512 cap\n");
}

int
main(void)
{
    test_risk_levels();
    test_risk_extract_amounts();
    test_risk_assess();
    test_rate_limit();
    test_audit();
    printf("ALL ai-policy-risk-audit tests PASSED\n");
    return 0;
}
