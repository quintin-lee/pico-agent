/**
 * @file test_compact_pure_units.c
 * @brief Direct unit tests for the pure functions in
 *        src/services/ai/coding/compact/coding_compact_tokens.c: context
 *        window resolution, threshold clamping, token estimation, UTF-8 safe
 *        slicing, snippet sanitization, and prompt-token adjustment. These
 *        drive auto-compaction triggers, so regressions here silently change
 *        when (or whether) long sessions get compacted.
 */
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/compact/coding_compact_priv.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_model_context_window(void)
{
    assert(coding_compact_model_context_window(NULL) == 128000);
    assert(coding_compact_model_context_window("") == 128000);
    assert(coding_compact_model_context_window("gemini-2.5-pro") == 1000000);
    assert(coding_compact_model_context_window("gpt-5-mini") == 400000);
    assert(coding_compact_model_context_window("kimi-k2-turbo") == 256000);
    assert(coding_compact_model_context_window("claude-sonnet-4-5") == 200000);
    assert(coding_compact_model_context_window("o3-mini") == 200000);
    assert(coding_compact_model_context_window("grok-3") == 131072);
    assert(coding_compact_model_context_window("gpt-3.5-turbo") == 16385);
    assert(coding_compact_model_context_window("gpt-4o") == 128000);
    /* Unknown models fall back to the 128k default. */
    assert(coding_compact_model_context_window("totally-unknown-model") == 128000);
    /* Provider-prefixed names resolve on the base name (o-series check). */
    assert(coding_compact_model_context_window("openai/o4-mini") == 200000);
}

static void
test_resolve_context_window(void)
{
    unsetenv("PICO_AGENT_CTX_WINDOW");
    /* Configured value >= 4096 wins over the model table. */
    assert(coding_compact_resolve_context_window_for_model(8192, "gpt-5") == 8192);
    /* Too-small configured values fall through to the model table. */
    assert(coding_compact_resolve_context_window_for_model(100, "gpt-5") == 400000);
    /* Env override within range wins over everything. */
    setenv("PICO_AGENT_CTX_WINDOW", "64000", 1);
    assert(coding_compact_resolve_context_window_for_model(8192, "gpt-5") == 64000);
    /* Out-of-range env values are ignored. */
    setenv("PICO_AGENT_CTX_WINDOW", "10", 1);
    assert(coding_compact_resolve_context_window_for_model(8192, "gpt-5") == 8192);
    unsetenv("PICO_AGENT_CTX_WINDOW");
}

static void
test_threshold_pct_clamping(void)
{
    assert(coding_compact_resolve_threshold_pct(-1) == -1); /* disabled */
    assert(coding_compact_resolve_threshold_pct(0) == 80);  /* default */
    assert(coding_compact_resolve_threshold_pct(10) == 40); /* floor */
    assert(coding_compact_resolve_threshold_pct(99) == 95); /* ceiling */
    assert(coding_compact_resolve_threshold_pct(70) == 70);
}

static void
test_estimate_text_tokens(void)
{
    assert(coding_compact_estimate_text_tokens(NULL) == 0);
    assert(coding_compact_estimate_text_tokens("") == 0);
    /* ASCII: (len+3)/4 plus a code-punctuation bonus. */
    size_t t1 = coding_compact_estimate_text_tokens("abcd");
    assert(t1 >= 1);
    size_t t2 = coding_compact_estimate_text_tokens(
        "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz");
    assert(t2 > t1);
    /* Multi-byte content costs more per character than ASCII. */
    size_t ascii4 = coding_compact_estimate_text_tokens("abcd");
    size_t cjk4 = coding_compact_estimate_text_tokens("你好世界");
    assert(cjk4 > ascii4);
    /* Never returns zero for non-empty input. */
    assert(coding_compact_estimate_text_tokens(" ") >= 1);
}

static void
test_estimate_message_tokens(void)
{
    csilk_json_t* msg = csilk_json_parse(
        "{\"role\":\"user\",\"content\":\"hello world this is a test message\"}");
    assert(msg != NULL);
    size_t with_content = coding_compact_estimate_json_msg_tokens(msg);
    assert(with_content > 6); /* 6 framing overhead + content */

    csilk_json_t* empty = csilk_json_parse("{\"role\":\"user\"}");
    assert(empty != NULL);
    assert(coding_compact_estimate_json_msg_tokens(empty) == 6);
    csilk_json_free(empty);

    /* tool_calls entries add name + arguments + 4 overhead each. */
    csilk_json_t* tc_msg = csilk_json_parse(
        "{\"role\":\"assistant\",\"tool_calls\":[{\"name\":\"shell_exec\","
        "\"arguments\":\"{\\\"command\\\":\\\"ls\\\"}\"}]}");
    assert(tc_msg != NULL);
    size_t tc_tokens = coding_compact_estimate_json_msg_tokens(tc_msg);
    assert(tc_tokens > with_content);
    csilk_json_free(tc_msg);
    csilk_json_free(msg);

    /* NULL / non-object inputs are zero, never crash. */
    assert(coding_compact_estimate_json_msg_tokens(NULL) == 0);
    csilk_json_t* arr = csilk_json_array();
    assert(coding_compact_estimate_json_msg_tokens(arr) == 0);
    csilk_json_free(arr);

    /* History sums message tokens. */
    csilk_json_t* hist = csilk_json_parse(
        "[{\"role\":\"user\",\"content\":\"one\"},{\"role\":\"assistant\",\"content\":\"two\"}]");
    assert(hist != NULL);
    size_t hist_tokens = coding_compact_estimate_history_tokens(hist);
    assert(hist_tokens >= 12); /* two messages * 6 framing */
    csilk_json_free(hist);
    assert(coding_compact_estimate_history_tokens(NULL) == 0);
}

static void
test_utf8_safe_slicing(void)
{
    /* ASCII passthrough. */
    assert(coding_compact_utf8_safe_prefix_len("abcdef", 3) == 3);
    assert(coding_compact_utf8_safe_prefix_len("ab", 10) == 2);
    assert(coding_compact_utf8_safe_prefix_len(NULL, 5) == 0);

    /* CJK "你好" = 6 bytes (3 each); cutting mid-character backs off to a
     * character boundary. */
    const char* cjk = "\xe4\xbd\xa0\xe5\xa5\xbd"; /* 你好 */
    assert(coding_compact_utf8_safe_prefix_len(cjk, 3) == 3);  /* full first char */
    assert(coding_compact_utf8_safe_prefix_len(cjk, 4) == 3);  /* backed off */
    assert(coding_compact_utf8_safe_prefix_len(cjk, 100) == 6);

    /* Suffix offset advances past continuation bytes to a boundary. */
    size_t slen = strlen(cjk);
    assert(coding_compact_utf8_safe_suffix_offset(cjk, slen, 100) == 0);
    size_t off = coding_compact_utf8_safe_suffix_offset(cjk, slen, 4);
    assert(off == 3 || off == 6); /* a valid boundary, never mid-char */
    assert(coding_compact_utf8_safe_suffix_offset(NULL, 5, 2) == 0);
}

static void
test_sanitize_snippet(void)
{
    char out[128];
    coding_compact_sanitize_snippet("line1\nline2\ttab", 100, out, sizeof(out));
    assert(strchr(out, '\n') == NULL);
    assert(strchr(out, '\t') == NULL);
    assert(strcmp(out, "line1 line2 tab") == 0);

    /* Truncation respects the byte cap and stays UTF-8 safe. */
    coding_compact_sanitize_snippet("abcdefghij", 4, out, sizeof(out));
    assert(strlen(out) <= 4);

    /* NULL/empty inputs produce empty output, never crash. */
    coding_compact_sanitize_snippet(NULL, 10, out, sizeof(out));
    assert(out[0] == '\0');
    coding_compact_sanitize_snippet("ok", 10, out, 0); /* cap 0: no-op */
}

static void
test_summary_and_bridge_detection(void)
{
    assert(coding_compact_is_summary_text("[Compacted conversation summary: x]"));
    assert(!coding_compact_is_summary_text("regular text"));
    assert(!coding_compact_is_summary_text(NULL));
    assert(coding_compact_is_bridge_text(
        "Acknowledged. I have the compacted context and will continue from here."));
    assert(!coding_compact_is_bridge_text("something else"));
}

static void
test_effective_and_adjusted_tokens(void)
{
    /* Effective context takes the max of estimate and last API prompt. */
    assert(coding_compact_effective_context_tokens(100, 0) == 100);
    assert(coding_compact_effective_context_tokens(100, 150) == 150);
    assert(coding_compact_effective_context_tokens(200, 150) == 200);

    /* Adjustment shrinks the prompt counter by the estimated saving, but
     * never below the post-compaction estimate, and never negative. */
    assert(coding_compact_adjust_prompt_tokens(0, 100, 50) == 0);
    assert(coding_compact_adjust_prompt_tokens(1000, 1000, 900) == 900);
    /* est_after >= est_before: no change. */
    assert(coding_compact_adjust_prompt_tokens(1000, 500, 600) == 1000);
    /* Saving larger than the counter floors at the estimate. */
    assert(coding_compact_adjust_prompt_tokens(100, 1000, 100) == 100);
}

static void
test_options_and_strings(void)
{
    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    assert(opts.trigger == CODING_COMPACT_TRIGGER_MANUAL);
    assert(opts.keep_min_messages == 4);
    assert(opts.allow_llm);
    assert(opts.run_hooks);

    assert(strcmp(coding_compact_trigger_to_string(CODING_COMPACT_TRIGGER_AUTO), "auto") == 0);
    assert(strcmp(coding_compact_trigger_to_string(CODING_COMPACT_TRIGGER_MID_TURN), "mid_turn") == 0);
    assert(strcmp(coding_compact_trigger_to_string(CODING_COMPACT_TRIGGER_OVERFLOW), "overflow") == 0);
    assert(strcmp(coding_compact_trigger_to_string(CODING_COMPACT_TRIGGER_MANUAL), "manual") == 0);
    assert(strcmp(coding_compact_strategy_to_string(CODING_COMPACT_STRATEGY_MICRO), "micro") == 0);
    assert(strcmp(coding_compact_strategy_to_string(CODING_COMPACT_STRATEGY_LLM), "llm") == 0);
    assert(strcmp(coding_compact_strategy_to_string(CODING_COMPACT_STRATEGY_HEURISTIC), "heuristic") == 0);
    assert(strcmp(coding_compact_strategy_to_string(CODING_COMPACT_STRATEGY_NONE), "none") == 0);

    coding_compact_result_t res = {0};
    coding_compact_result_free(&res); /* NULL summary: no crash */
    coding_compact_result_free(NULL);
}

int
main(void)
{
    test_model_context_window();
    test_resolve_context_window();
    test_threshold_pct_clamping();
    test_estimate_text_tokens();
    test_estimate_message_tokens();
    test_utf8_safe_slicing();
    test_sanitize_snippet();
    test_summary_and_bridge_detection();
    test_effective_and_adjusted_tokens();
    test_options_and_strings();
    printf("PASS test_compact_pure_units\n");
    return 0;
}