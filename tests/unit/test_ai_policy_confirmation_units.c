/**
 * @file test_ai_policy_confirmation_units.c
 * @brief Direct unit tests for confirmation token hashing, signing, binding, replay protection, batch tokens and drafts.
 */
#include "services/ai/policy/confirmation.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* EMPTY_SHA256 =
    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

static void
test_hash_and_secret_helpers(void)
{
    const char* secret = "unit-test-secret";
    ai_confirmation_set_secret(secret);
    assert(strcmp(ai_confirmation_get_secret(), secret) == 0);

    assert(ai_confirmation_constant_time_memcmp("abc", "abc", 3) == 0);
    assert(ai_confirmation_constant_time_memcmp("abc", "abd", 3) != 0);
    assert(ai_confirmation_constant_time_memcmp(NULL, "abc", 3) != 0);
    assert(ai_confirmation_constant_time_memcmp("abc", NULL, 3) != 0);

    char h1[65], h2[65], h3[65], h4[65], h5[65];
    csilk_json_t* a = csilk_json_parse("{\"b\":2,\"a\":1,\"token\":\"temp\"}");
    csilk_json_t* b = csilk_json_parse("{\"a\":1,\"b\":2,\"draft_token\":\"zzz\"}");
    csilk_json_t* c = csilk_json_parse("{\"a\":1,\"b\":3}");
    csilk_json_t* empty = csilk_json_parse("{}");
    csilk_json_t* arr = csilk_json_parse("[1,2]");
    ai_confirmation_hash_args(a, h1, sizeof(h1));
    ai_confirmation_hash_args(b, h2, sizeof(h2));
    ai_confirmation_hash_args(c, h3, sizeof(h3));
    ai_confirmation_hash_args(NULL, h4, sizeof(h4));
    ai_confirmation_hash_args(arr, h5, sizeof(h5));
    assert(strlen(h1) == 64);
    assert(strcmp(h1, h2) == 0);
    assert(strcmp(h1, h3) != 0);
    assert(strcmp(h4, EMPTY_SHA256) == 0);
    char empty_hash[65];
    ai_confirmation_hash_args(empty, empty_hash, sizeof(empty_hash));
    assert(strcmp(h5, empty_hash) == 0);

    char small[10] = "keep";
    ai_confirmation_hash_args(a, small, sizeof(small));
    assert(strcmp(small, "keep") == 0);
    ai_confirmation_hash_args(a, NULL, 65);
    csilk_json_free(a);
    csilk_json_free(b);
    csilk_json_free(c);
    csilk_json_free(empty);
    csilk_json_free(arr);
    printf("[PASS] canonical args hash, token-field exclusion, secret and constant-time compare\n");
}

static void
test_bound_token_lifecycle(void)
{
    ai_confirmation_set_secret("unit-test-secret");
    ai_confirmation_reset_nonce_cache();
    csilk_json_t* args = csilk_json_parse("{\"amount\":100,\"account\":\"A\"}");
    csilk_json_t* other = csilk_json_parse("{\"amount\":101,\"account\":\"A\"}");

    char* tok = ai_confirmation_create_bound_token(11, 22, "confirm_pay", args, AI_RISK_HIGH, 0);
    assert(tok != NULL);
    assert(strncmp(tok, "mf_v2.v2|", 9) == 0);
    assert(ai_confirmation_verify_and_consume(12, 22, "confirm_pay", args, tok) == AI_CONFIRM_ERR_USER_MISMATCH);
    assert(ai_confirmation_verify_and_consume(11, 23, "confirm_pay", args, tok) == AI_CONFIRM_ERR_SESSION_MISMATCH);
    assert(ai_confirmation_verify_and_consume(11, 22, "confirm_x", args, tok) == AI_CONFIRM_ERR_TOOL_MISMATCH);
    assert(ai_confirmation_verify_and_consume(11, 22, "confirm_pay", other, tok) == AI_CONFIRM_ERR_ARGS_MISMATCH);
    assert(ai_confirmation_verify_and_consume(11, 22, "confirm_pay", args, tok) == AI_CONFIRM_OK);
    assert(ai_confirmation_verify_and_consume(11, 22, "confirm_pay", args, tok) == AI_CONFIRM_ERR_REPLAY);
    free(tok);

    tok = ai_confirmation_create_bound_token(11, 22, "confirm_pay", args, AI_RISK_HIGH, -10);
    assert(tok != NULL);
    assert(ai_confirmation_verify_and_consume(11, 22, "confirm_pay", args, tok) == AI_CONFIRM_ERR_EXPIRED);
    free(tok);

    tok = ai_confirmation_create_bound_token(11, 22, "confirm_pay", args, AI_RISK_HIGH, 60);
    assert(tok != NULL);
    size_t n = strlen(tok);
    tok[n - 1] = (tok[n - 1] == 'a') ? 'b' : 'a';
    assert(ai_confirmation_verify_and_consume(11, 22, "confirm_pay", args, tok) == AI_CONFIRM_ERR_SIGNATURE);
    free(tok);

    assert(ai_confirmation_verify_and_consume(11, 22, "confirm_pay", args, NULL) == AI_CONFIRM_ERR_FORMAT);
    assert(ai_confirmation_verify_and_consume(11, 22, "confirm_pay", args, "not-a-token") == AI_CONFIRM_ERR_FORMAT);
    assert(ai_confirmation_verify_and_consume(11, 22, "confirm_pay", args, "mf_v2.bad") == AI_CONFIRM_ERR_FORMAT);
    assert(ai_confirmation_create_bound_token(1, 2, NULL, args, AI_RISK_HIGH, 60) == NULL);
    assert(ai_confirmation_create_bound_token(1, 2, "", args, AI_RISK_HIGH, 60) == NULL);
    csilk_json_free(args);
    csilk_json_free(other);
    printf("[PASS] bound token binding checks, expiry, signature tamper, replay and format errors\n");
}

static void
test_batch_and_legacy_tokens(void)
{
    ai_confirmation_set_secret("unit-test-secret");
    ai_confirmation_reset_nonce_cache();

    csilk_json_t* actions = csilk_json_parse(
        "[{\"action\":\"transfer\",\"amount\":100},{\"action\":\"notify\",\"to\":\"alice\"}]");
    csilk_json_t* reordered = csilk_json_parse(
        "[{\"action\":\"notify\",\"to\":\"alice\"},{\"action\":\"transfer\",\"amount\":100}]");
    csilk_json_t* changed = csilk_json_parse(
        "[{\"action\":\"transfer\",\"amount\":101},{\"action\":\"notify\",\"to\":\"alice\"}]");
    csilk_json_t* empty_arr = csilk_json_parse("[]");
    char h1[65], h2[65], h3[65], h4[65], h5[65];
    ai_confirmation_hash_batch_actions(actions, h1, sizeof(h1));
    ai_confirmation_hash_batch_actions(actions, h2, sizeof(h2));
    ai_confirmation_hash_batch_actions(reordered, h3, sizeof(h3));
    ai_confirmation_hash_batch_actions(changed, h4, sizeof(h4));
    ai_confirmation_hash_batch_actions(empty_arr, h5, sizeof(h5));
    assert(strcmp(h1, h2) == 0);
    assert(strcmp(h1, h3) != 0);
    assert(strcmp(h1, h4) != 0);
    assert(strcmp(h5, EMPTY_SHA256) == 0);
    ai_confirmation_hash_batch_actions(NULL, h5, sizeof(h5));
    assert(strcmp(h5, EMPTY_SHA256) == 0);

    char* tok = ai_confirmation_create_batch_token(5, 6, actions, AI_RISK_HIGH, 0);
    assert(tok != NULL && strncmp(tok, "mf_batch_v1.", 12) == 0);
    assert(ai_confirmation_verify_and_consume_batch(99, 6, actions, tok) == AI_CONFIRM_ERR_USER_MISMATCH);
    assert(ai_confirmation_verify_and_consume_batch(5, 7, actions, tok) == AI_CONFIRM_ERR_SESSION_MISMATCH);
    assert(ai_confirmation_verify_and_consume_batch(5, 6, changed, tok) == AI_CONFIRM_ERR_ARGS_MISMATCH);
    assert(ai_confirmation_verify_and_consume_batch(5, 6, actions, tok) == AI_CONFIRM_OK);
    assert(ai_confirmation_verify_and_consume_batch(5, 6, actions, tok) == AI_CONFIRM_ERR_REPLAY);
    free(tok);
    assert(ai_confirmation_create_batch_token(5, 6, NULL, AI_RISK_HIGH, 0) == NULL);
    assert(ai_confirmation_verify_and_consume_batch(5, 6, NULL, "x") == AI_CONFIRM_ERR_FORMAT);
    assert(ai_confirmation_verify_and_consume_batch(5, 6, actions, NULL) == AI_CONFIRM_ERR_FORMAT);

    tok = ai_confirmation_create_batch_token(5, 6, actions, AI_RISK_HIGH, -5);
    assert(tok != NULL);
    assert(ai_confirmation_verify_and_consume_batch(5, 6, actions, tok) == AI_CONFIRM_ERR_EXPIRED);
    free(tok);

    ai_confirmation_reset_nonce_cache();
    char* legacy = ai_confirmation_create_token(77, 123.5, "acct", NULL);
    assert(legacy != NULL && strncmp(legacy, "mf_v2.", 6) == 0);
    assert(ai_confirmation_verify_token(77, 123.5, "acct", NULL, legacy) == 1);
    assert(ai_confirmation_verify_token(77, 123.5, "acct", NULL, legacy) == 0);
    assert(ai_confirmation_verify_token(77, 123.5, "acct", NULL, "bad") == 0);
    free(legacy);

    csilk_json_free(actions);
    csilk_json_free(reordered);
    csilk_json_free(changed);
    csilk_json_free(empty_arr);
    printf("[PASS] batch action hash/token lifecycle and legacy token compatibility\n");
}

static void
test_nonce_nonce_strerror_and_draft(void)
{
    ai_confirmation_reset_nonce_cache();
    assert(ai_confirmation_consume_custom_nonce(NULL, 1, 0) == AI_CONFIRM_ERR_FORMAT);
    assert(ai_confirmation_consume_custom_nonce("", 1, 0) == AI_CONFIRM_ERR_FORMAT);
    assert(ai_confirmation_consume_custom_nonce("nonce-x", 0, 0) == AI_CONFIRM_ERR_FORMAT);
    assert(ai_confirmation_consume_custom_nonce("nonce-x", 5, 0) == AI_CONFIRM_OK);
    assert(ai_confirmation_consume_custom_nonce("nonce-x", 5, 0) == AI_CONFIRM_ERR_REPLAY);
    ai_confirmation_reset_nonce_cache();
    assert(ai_confirmation_consume_custom_nonce("nonce-x", 5, 0) == AI_CONFIRM_OK);

    assert(strcmp(ai_confirmation_strerror(AI_CONFIRM_OK), "Confirmed valid") == 0);
    assert(strstr(ai_confirmation_strerror(AI_CONFIRM_ERR_FORMAT), "invalid format") != NULL);
    assert(strstr(ai_confirmation_strerror(AI_CONFIRM_ERR_EXPIRED), "expired") != NULL);
    assert(strstr(ai_confirmation_strerror(AI_CONFIRM_ERR_USER_MISMATCH), "User identity") != NULL);
    assert(strstr(ai_confirmation_strerror(AI_CONFIRM_ERR_SESSION_MISMATCH), "Session") != NULL);
    assert(strstr(ai_confirmation_strerror(AI_CONFIRM_ERR_TOOL_MISMATCH), "tool mismatch") != NULL);
    assert(strstr(ai_confirmation_strerror(AI_CONFIRM_ERR_ARGS_MISMATCH), "parameters") != NULL);
    assert(strstr(ai_confirmation_strerror(AI_CONFIRM_ERR_REPLAY), "already used") != NULL);
    assert(strstr(ai_confirmation_strerror(AI_CONFIRM_ERR_SIGNATURE), "signature") != NULL);
    assert(strcmp(ai_confirmation_strerror((ai_confirmation_status_t)-99), "Unknown confirmation error") == 0);

    ai_confirmation_draft_t* draft =
        ai_confirmation_draft_create("confirm_pay", "Pay invoice", "{\"amount\":123}", "Irreversible");
    assert(draft != NULL);
    assert(strncmp(draft->draft_id, "draft_", 6) == 0);
    assert(strcmp(draft->action_name, "confirm_pay") == 0);
    assert(strcmp(draft->summary, "Pay invoice") == 0);
    assert(strcmp(draft->payload_json, "{\"amount\":123}") == 0);
    assert(draft->requires_confirmation);
    assert(strcmp(draft->warning_message, "Irreversible") == 0);

    char* json = ai_confirmation_draft_to_json(draft);
    assert(json != NULL);
    csilk_json_t* parsed = csilk_json_parse(json);
    assert(parsed != NULL);
    assert(csilk_json_bool_value(csilk_json_get(parsed, "requires_confirmation")));
    assert(strcmp(csilk_json_get_string(parsed, "draft_id"), draft->draft_id) == 0);
    assert(strcmp(csilk_json_get_string(parsed, "action_name"), "confirm_pay") == 0);
    assert(strcmp(csilk_json_get_string(parsed, "warning"), "Irreversible") == 0);
    const csilk_json_t* payload = csilk_json_get(parsed, "payload");
    assert(payload != NULL && csilk_json_number_value(csilk_json_get(payload, "amount")) == 123.0);
    csilk_json_free(parsed);
    free(json);
    ai_confirmation_draft_free(draft);
    ai_confirmation_draft_free(NULL);

    ai_confirmation_draft_t* minimal = ai_confirmation_draft_create("confirm_x", NULL, NULL, NULL);
    assert(minimal != NULL);
    json = ai_confirmation_draft_to_json(minimal);
    parsed = csilk_json_parse(json);
    assert(strcmp(csilk_json_get_string(parsed, "summary"), "High-risk operation confirmation") == 0);
    assert(strcmp(csilk_json_get_string(parsed, "warning"), "") == 0);
    csilk_json_free(parsed);
    free(json);
    ai_confirmation_draft_free(minimal);

    json = ai_confirmation_draft_to_json(NULL);
    assert(strcmp(json, "{}") == 0);
    free(json);
    ai_confirmation_set_secret(NULL);
    printf("[PASS] custom nonce replay, strerror texts and draft JSON serialization\n");
}

int
main(void)
{
    test_hash_and_secret_helpers();
    test_bound_token_lifecycle();
    test_batch_and_legacy_tokens();
    test_nonce_nonce_strerror_and_draft();
    printf("ALL ai-policy-confirmation tests PASSED\n");
    return 0;
}
