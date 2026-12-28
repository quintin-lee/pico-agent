/**
 * @file test_ai_tools_mask_units.c
 * @brief Direct unit tests for privacy modes, PII text masking and JSON amount/field masking.
 */
#include "csilk/csilk.h"
#include "services/ai/tools/mask.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
test_privacy_modes(void)
{
    assert(ai_privacy_mode_parse(NULL) == AI_PRIVACY_FULL);
    assert(ai_privacy_mode_parse("") == AI_PRIVACY_FULL);
    assert(ai_privacy_mode_parse("unknown") == AI_PRIVACY_FULL);
    assert(ai_privacy_mode_parse("full") == AI_PRIVACY_FULL);
    assert(ai_privacy_mode_parse("quantized") == AI_PRIVACY_QUANTIZED);
    assert(ai_privacy_mode_parse("QUANTIZED") == AI_PRIVACY_QUANTIZED);
    assert(ai_privacy_mode_parse("1") == AI_PRIVACY_QUANTIZED);
    assert(ai_privacy_mode_parse("ratio_only") == AI_PRIVACY_RATIO_ONLY);
    assert(ai_privacy_mode_parse("RATIO") == AI_PRIVACY_RATIO_ONLY);
    assert(strcmp(ai_privacy_mode_to_string(AI_PRIVACY_FULL), "full") == 0);
    assert(strcmp(ai_privacy_mode_to_string(AI_PRIVACY_QUANTIZED), "quantized") == 0);
    assert(strcmp(ai_privacy_mode_to_string(AI_PRIVACY_RATIO_ONLY), "ratio_only") == 0);
    assert(ai_privacy_mode_effective(AI_PRIVACY_FULL, AI_PRIVACY_QUANTIZED, AI_PRIVACY_FULL) ==
           AI_PRIVACY_QUANTIZED);
    assert(ai_privacy_mode_effective(AI_PRIVACY_FULL, AI_PRIVACY_QUANTIZED, AI_PRIVACY_RATIO_ONLY) ==
           AI_PRIVACY_RATIO_ONLY);

    unsetenv("PICO_AGENT_AI_PRIVACY_MODE");
    unsetenv("PICO_AGENT_AI_MASK_AMOUNTS");
    assert(ai_privacy_mode_from_env() == AI_PRIVACY_FULL);
    assert(!ai_mask_amounts_enabled());
    setenv("PICO_AGENT_AI_MASK_AMOUNTS", "1", 1);
    assert(ai_privacy_mode_from_env() == AI_PRIVACY_QUANTIZED);
    assert(ai_mask_amounts_enabled());
    setenv("PICO_AGENT_AI_PRIVACY_MODE", "ratio_only", 1);
    assert(ai_privacy_mode_from_env() == AI_PRIVACY_RATIO_ONLY);
    setenv("PICO_AGENT_AI_PRIVACY_MODE", "bogus", 1);
    assert(ai_privacy_mode_from_env() == AI_PRIVACY_FULL);
    assert(!ai_mask_amounts_enabled());
    unsetenv("PICO_AGENT_AI_PRIVACY_MODE");
    unsetenv("PICO_AGENT_AI_MASK_AMOUNTS");
    printf("[PASS] privacy mode parsing/effective/env precedence\n");
}

static void
test_pii_text(void)
{
    char out[256];
    ai_mask_pii_text(NULL, out, sizeof(out));
    assert(out[0] == '\0');
    ai_mask_pii_text("13812345678", NULL, 10);
    ai_mask_pii_text("13812345678", out, 0);
    const char* in = "phone 13812345678 email alice@example.com id 110101199001011234 "
                     "card 6222021234567890123";
    ai_mask_pii_text(in, out, sizeof(out));
    assert(strcmp(out, "phone 138****5678 email a****@example.com id 110101********1234 "
                      "card ***************0123") == 0);
    assert(strlen(in) == strlen(out));

    char inplace[32];
    strcpy(inplace, "13812345678");
    ai_mask_pii_text(inplace, inplace, sizeof(inplace));
    assert(strcmp(inplace, "138****5678") == 0);

    char truncated[8];
    ai_mask_pii_text("13812345678", truncated, sizeof(truncated));
    assert(strlen(truncated) == 7);
    printf("[PASS] equal-length PII masking for phone/email/ID/bank card\n");
}

static void
test_json_mask_full_and_quantized(void)
{
    const char* raw = "{\"user_id\":7,\"phone\":\"13812345678\","
                      "\"url\":\"http://x/13812345678\",\"amount\":12345,"
                      "\"name\":\"alice@example.com\",\"active\":true,\"missing\":null}";
    char* out = ai_mask_tool_result_ex("custom_tool", raw, AI_PRIVACY_FULL);
    assert(out != NULL);
    csilk_json_t* j = csilk_json_parse(out);
    assert(j != NULL);
    assert(csilk_json_get(j, "user_id") == NULL);
    assert(strcmp(csilk_json_get_string(j, "phone"), "138****5678") == 0);
    assert(strcmp(csilk_json_get_string(j, "url"), "http://x/13812345678") == 0);
    assert(csilk_json_get_number(j, "amount") == 12345.0);
    assert(strcmp(csilk_json_get_string(j, "name"), "a****@example.com") == 0);
    assert(csilk_json_get_bool(j, "active") == true);
    assert(csilk_json_is_null(csilk_json_get(j, "missing")));
    csilk_json_free(j);
    free(out);

    const char* rawq = "{\"amount\":12345,\"balance\":\"98765\",\"cost\":0.0123,"
                       "\"label\":\"13812345678\",\"url\":\"http://x/13812345678\"}";
    out = ai_mask_tool_result_ex("custom_tool", rawq, AI_PRIVACY_QUANTIZED);
    assert(out != NULL);
    j = csilk_json_parse(out);
    assert(j != NULL);
    assert(fabs(csilk_json_get_number(j, "amount") - 10000.0) < 1e-6);
    assert(strcmp(csilk_json_get_string(j, "balance"), "100000") == 0);
    assert(fabs(csilk_json_get_number(j, "cost") - 0.01) < 1e-9);
    assert(strcmp(csilk_json_get_string(j, "label"), "138****5678") == 0);
    assert(strcmp(csilk_json_get_string(j, "url"), "http://x/13812345678") == 0);
    csilk_json_free(j);
    free(out);
    printf("[PASS] FULL/QUANTIZED JSON field drop, PII and amount masking\n");
}

static void
test_json_mask_ratio_and_modes(void)
{
    const char* raw = "{\"user_id\":9,\"amount\":12345,\"quantity\":3,\"balance\":500,"
                      "\"label\":\"13812345678\","
                      "\"items\":[{\"current_value\":100,\"quantity\":2},{\"current_value\":300}]}";
    char* out = ai_mask_workflow_context_ex("wf", raw, AI_PRIVACY_RATIO_ONLY);
    assert(out != NULL);
    csilk_json_t* j = csilk_json_parse(out);
    assert(j != NULL);
    assert(csilk_json_get(j, "user_id") == NULL);
    assert(csilk_json_get(j, "amount") == NULL);
    assert(csilk_json_get(j, "quantity") == NULL);
    assert(csilk_json_get(j, "balance") == NULL);
    assert(strcmp(csilk_json_get_string(j, "label"), "138****5678") == 0);
    const csilk_json_t* items = csilk_json_get(j, "items");
    assert(items && csilk_json_array_size(items) == 2);
    const csilk_json_t* it0 = csilk_json_array_get(items, 0);
    const csilk_json_t* it1 = csilk_json_array_get(items, 1);
    assert(csilk_json_get(it0, "quantity") == NULL);
    assert(fabs(csilk_json_get_number(it0, "weight_pct") - 25.0) < 1e-9);
    assert(fabs(csilk_json_get_number(it1, "weight_pct") - 75.0) < 1e-9);
    csilk_json_free(j);
    free(out);

    const char* plain = "{\"user_id\":7,\"secret\":\"13812345678\"}";
    char* skipped = ai_mask_tool_result_ex("web_search", plain, AI_PRIVACY_RATIO_ONLY);
    assert(skipped && strcmp(skipped, plain) == 0);
    free(skipped);
    skipped = ai_mask_tool_result_ex("calculate_loan_repayment", plain, AI_PRIVACY_RATIO_ONLY);
    assert(skipped && strcmp(skipped, plain) == 0);
    free(skipped);
    char* masked = ai_mask_tool_result_ex("calculate_loan_repayment", plain, AI_PRIVACY_FULL);
    assert(masked && strcmp(masked, plain) != 0);
    free(masked);

    assert(ai_mask_tool_result_ex("t", NULL, AI_PRIVACY_FULL) == NULL);
    assert(ai_mask_workflow_context_ex("wf", NULL, AI_PRIVACY_FULL) == NULL);
    char* text = ai_mask_tool_result_ex("custom", "call 13812345678", AI_PRIVACY_FULL);
    assert(text && strcmp(text, "call 138****5678") == 0);
    free(text);
    char* wftext = ai_mask_workflow_context_ex("wf", "mail alice@example.com", AI_PRIVACY_FULL);
    assert(wftext && strcmp(wftext, "mail a****@example.com") == 0);
    free(wftext);
    printf("[PASS] RATIO_ONLY drops/injects weights, skip lists and plain-text fallback\n");
}

int
main(void)
{
    test_privacy_modes();
    test_pii_text();
    test_json_mask_full_and_quantized();
    test_json_mask_ratio_and_modes();
    printf("ALL ai-tools-mask tests PASSED\n");
    return 0;
}
