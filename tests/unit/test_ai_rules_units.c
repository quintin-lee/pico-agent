/**
 * @file test_ai_rules_units.c
 * @brief Direct unit tests for the pure AI domain rules in
 *        src/domain/ai/rules.c: session title validation, context-size
 *        clamping, token cost accounting (including cached-input pricing),
 *        cached-input multipliers per driver/model, the model price table
 *        with per-side overrides, provider-id safety, and — most
 *        security-relevant — the URL validator's SSRF guard that rejects
 *        loopback/private/link-local/reserved targets before any fetch.
 */
#include "domain/ai/rules.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_validate_session_title(void)
{
    char out[160];
    char err[128];

    /* NULL output buffer is an error. */
    assert(mf_ai_rule_validate_session_title("x", NULL, 0, err, sizeof(err)) == -1);

    /* Empty/NULL title falls back to the default. */
    assert(mf_ai_rule_validate_session_title(NULL, out, sizeof(out), err, sizeof(err)) == 0);
    assert(strcmp(out, "New chat") == 0);
    assert(mf_ai_rule_validate_session_title("", out, sizeof(out), err, sizeof(err)) == 0);
    assert(strcmp(out, "New chat") == 0);

    /* A normal title is copied verbatim. */
    assert(mf_ai_rule_validate_session_title("My Session", out, sizeof(out), err, sizeof(err)) == 0);
    assert(strcmp(out, "My Session") == 0);

    /* Exactly 128 chars is allowed; 129 is rejected with a message. */
    char big[130];
    memset(big, 'a', 128);
    big[128] = '\0';
    assert(mf_ai_rule_validate_session_title(big, out, sizeof(out), err, sizeof(err)) == 0);
    assert(strlen(out) == 128);
    memset(big, 'b', 129);
    big[129] = '\0';
    assert(mf_ai_rule_validate_session_title(big, out, sizeof(out), err, sizeof(err)) == -1);
    assert(strstr(err, "128") != NULL);
}

static void
test_clamp_context_size(void)
{
    assert(mf_ai_rule_clamp_context_size(0) == 5);
    assert(mf_ai_rule_clamp_context_size(4) == 5);   /* floor */
    assert(mf_ai_rule_clamp_context_size(-10) == 5); /* negative clamped to floor */
    assert(mf_ai_rule_clamp_context_size(101) == 100); /* ceiling */
    assert(mf_ai_rule_clamp_context_size(1000) == 100);
    assert(mf_ai_rule_clamp_context_size(50) == 50); /* passthrough */
    assert(mf_ai_rule_clamp_context_size(5) == 5);
    assert(mf_ai_rule_clamp_context_size(100) == 100);
}

static void
test_token_cost(void)
{
    double cost = 0;
    /* 1M prompt tokens at $3/M == $3.00. */
    assert(mf_ai_rule_calculate_token_cost(1000000, 0, 3.0, 0.0, &cost) == 0);
    assert(fabs(cost - 3.0) < 1e-9);

    /* NULL out is an error. */
    assert(mf_ai_rule_calculate_token_cost(100, 0, 1.0, 1.0, NULL) == -1);

    /* Negative inputs are rejected. */
    assert(mf_ai_rule_calculate_token_cost(-1, 0, 1.0, 1.0, &cost) == -1);
    assert(mf_ai_rule_calculate_token_cost(0, -1, 1.0, 1.0, &cost) == -1);
    assert(mf_ai_rule_calculate_token_cost(0, 0, -1.0, 1.0, &cost) == -1);

    /* Zero tokens cost zero. */
    assert(mf_ai_rule_calculate_token_cost(0, 0, 5.0, 5.0, &cost) == 0);
    assert(cost == 0.0);
}

static void
test_token_cost_ex_cached(void)
{
    double cost = 0;
    /* prompt=1M, cached=1M, completion=0; cached price $0.30/M => $0.30. */
    assert(mf_ai_rule_calculate_token_cost_ex(1000000, 1000000, 0, 3.0, 0.30, 0.0, &cost) == 0);
    assert(fabs(cost - 0.30) < 1e-9);

    /* Mixed: prompt=1M, cached=0.5M, completion=0.5M.
     * uncached 0.5M * $3/M = $1.50; cached 0.5M * $0.30/M = $0.15;
     * completion 0.5M * $15/M = $7.50; total $9.15. */
    assert(mf_ai_rule_calculate_token_cost_ex(
               1000000, 500000, 500000, 3.0, 0.30, 15.0, &cost) == 0);
    assert(fabs(cost - 9.15) < 1e-9);

    /* cached_tokens > prompt_tokens is clamped to prompt (no negative uncached). */
    assert(mf_ai_rule_calculate_token_cost_ex(
               100, 500, 0, 3.0, 0.30, 0.0, &cost) == 0);
    assert(cost >= 0.0);

    /* Negative inputs rejected. */
    assert(mf_ai_rule_calculate_token_cost_ex(-1, 0, 0, 1.0, 1.0, 1.0, &cost) == -1);
    assert(mf_ai_rule_calculate_token_cost_ex(0, 0, 0, 1.0, -1.0, 1.0, &cost) == -1);
}

static void
test_cached_input_multiplier(void)
{
    /* Driver-based discounts. */
    assert(fabs(mf_ai_rule_cached_input_multiplier(NULL, "anthropic") - 0.10) < 1e-9);
    assert(fabs(mf_ai_rule_cached_input_multiplier(NULL, "claude") - 0.10) < 1e-9);
    assert(fabs(mf_ai_rule_cached_input_multiplier(NULL, "dashscope") - 0.10) < 1e-9);
    assert(fabs(mf_ai_rule_cached_input_multiplier(NULL, "gemini") - 0.25) < 1e-9);
    /* Model-based discounts when driver is unknown. */
    assert(fabs(mf_ai_rule_cached_input_multiplier("claude-3", NULL) - 0.10) < 1e-9);
    assert(fabs(mf_ai_rule_cached_input_multiplier("deepseek-v3", NULL) - 0.10) < 1e-9);
    assert(fabs(mf_ai_rule_cached_input_multiplier("gemini-2.5", NULL) - 0.25) < 1e-9);
    /* Default. */
    assert(fabs(mf_ai_rule_cached_input_multiplier("gpt-4o", "openai") - 0.50) < 1e-9);
    assert(fabs(mf_ai_rule_cached_input_multiplier(NULL, NULL) - 0.50) < 1e-9);
}

static void
test_model_prices(void)
{
    double in_p = 0, out_p = 0;

    /* Default table entry for an unknown model. */
    assert(mf_ai_rule_model_prices(NULL, "unknown-model", NULL, NULL, &in_p, &out_p) == 0);
    assert(fabs(in_p - 0.50) < 1e-9 && fabs(out_p - 1.50) < 1e-9);

    /* Specific models. */
    assert(mf_ai_rule_model_prices(NULL, "gpt-4o-mini", NULL, NULL, &in_p, &out_p) == 0);
    assert(fabs(in_p - 0.15) < 1e-9 && fabs(out_p - 0.60) < 1e-9);
    assert(mf_ai_rule_model_prices(NULL, "gpt-5", NULL, NULL, &in_p, &out_p) == 0);
    assert(fabs(in_p - 1.25) < 1e-9 && fabs(out_p - 10.00) < 1e-9);
    assert(mf_ai_rule_model_prices(NULL, "claude-opus-4", NULL, NULL, &in_p, &out_p) == 0);
    assert(fabs(in_p - 15.00) < 1e-9 && fabs(out_p - 75.00) < 1e-9);
    assert(mf_ai_rule_model_prices(NULL, "claude-haiku", NULL, NULL, &in_p, &out_p) == 0);
    assert(fabs(in_p - 0.80) < 1e-9 && fabs(out_p - 4.00) < 1e-9);

    /* ollama provider is free. */
    assert(mf_ai_rule_model_prices("ollama", "llama3", NULL, NULL, &in_p, &out_p) == 0);
    assert(in_p == 0.0 && out_p == 0.0);

    /* Per-side overrides: >0 wins, 0 keeps the table value, <0 is an error
     * (validated up front). */
    double pin = 7.0, pout = 0.0;
    assert(mf_ai_rule_model_prices(NULL, "gpt-4o", &pin, &pout, &in_p, &out_p) == 0);
    assert(fabs(in_p - 7.0) < 1e-9);   /* positive override applied */
    assert(fabs(out_p - 10.00) < 1e-9); /* 0 keeps the table default */

    /* Negative provider prices are rejected outright. */
    double bad = -5.0;
    assert(mf_ai_rule_model_prices(NULL, "gpt-4o", &bad, NULL, &in_p, &out_p) == -1);
    assert(mf_ai_rule_model_prices(NULL, "gpt-4o", NULL, &bad, &in_p, &out_p) == -1);

    /* NULL outputs rejected. */
    assert(mf_ai_rule_model_prices(NULL, "gpt-4o", NULL, NULL, NULL, &out_p) == -1);
    assert(mf_ai_rule_model_prices(NULL, "gpt-4o", NULL, NULL, &in_p, NULL) == -1);
}

static void
test_is_safe_provider(void)
{
    assert(mf_ai_rule_is_safe_provider("openai"));
    assert(mf_ai_rule_is_safe_provider("my_provider"));
    assert(mf_ai_rule_is_safe_provider("my-provider"));
    assert(mf_ai_rule_is_safe_provider("Provider123"));

    /* Empty/NULL rejected. */
    assert(!mf_ai_rule_is_safe_provider(NULL));
    assert(!mf_ai_rule_is_safe_provider(""));

    /* Path/traversal/shell metacharacters rejected. */
    assert(!mf_ai_rule_is_safe_provider("../etc"));
    assert(!mf_ai_rule_is_safe_provider("a/b"));
    assert(!mf_ai_rule_is_safe_provider("a b"));
    assert(!mf_ai_rule_is_safe_provider("a;b"));
    assert(!mf_ai_rule_is_safe_provider("a$(x)"));

    /* Over-length rejected. */
    char big[40];
    memset(big, 'a', 33);
    big[33] = '\0';
    assert(!mf_ai_rule_is_safe_provider(big));
    memset(big, 'a', 32);
    big[32] = '\0';
    assert(mf_ai_rule_is_safe_provider(big));
}

/* ---- SSRF guard (the security-critical part) ---- */

static void
test_validate_url_rejects_internal(void)
{
    /* Non-HTTP schemes and malformed URLs. */
    assert(!mf_ai_rule_validate_url(NULL, 0));
    assert(!mf_ai_rule_validate_url("", 100));
    assert(!mf_ai_rule_validate_url("ftp://example.com/x", 100));
    assert(!mf_ai_rule_validate_url("file:///etc/passwd", 100));
    assert(!mf_ai_rule_validate_url("example.com/no-scheme", 100));
    assert(!mf_ai_rule_validate_url("http://", 100)); /* no host */

    /* Loopback and private IPv4 ranges. */
    assert(!mf_ai_rule_validate_url("http://127.0.0.1/x", 100));
    assert(!mf_ai_rule_validate_url("http://127.1.2.3/x", 100));
    assert(!mf_ai_rule_validate_url("http://localhost/x", 100));
    assert(!mf_ai_rule_validate_url("http://LOCALHOST/x", 100));
    assert(!mf_ai_rule_validate_url("http://10.0.0.5/x", 100));
    assert(!mf_ai_rule_validate_url("http://192.168.1.1/x", 100));
    assert(!mf_ai_rule_validate_url("http://172.16.0.1/x", 100));
    assert(!mf_ai_rule_validate_url("http://172.31.255.1/x", 100));
    assert(!mf_ai_rule_validate_url("http://169.254.1.1/x", 100));
    assert(!mf_ai_rule_validate_url("http://0.0.0.0/x", 100));
    assert(!mf_ai_rule_validate_url("http://255.255.255.255/x", 100));

    /* Reserved TLDs. */
    assert(!mf_ai_rule_validate_url("http://printer.local/x", 100));
    assert(!mf_ai_rule_validate_url("http://svc.internal/x", 100));
    assert(!mf_ai_rule_validate_url("http://nas.lan/x", 100));

    /* IPv6 loopback / unspecified / unique-local. */
    assert(!mf_ai_rule_validate_url("http://[::1]/x", 100));
    assert(!mf_ai_rule_validate_url("http://[::]/x", 100));
    assert(!mf_ai_rule_validate_url("http://[fc00::1]/x", 100));
    assert(!mf_ai_rule_validate_url("http://[fd12::1]/x", 100));

    /* Userinfo prefix cannot smuggle a private host past the check. */
    assert(!mf_ai_rule_validate_url("http://user@127.0.0.1/x", 100));
    assert(!mf_ai_rule_validate_url("http://user:pass@localhost/x", 100));

    /* Port suffixes do not defeat the host extraction. */
    assert(!mf_ai_rule_validate_url("http://127.0.0.1:8080/x", 100));
    assert(!mf_ai_rule_validate_url("http://localhost:443", 100));
}

static void
test_validate_url_accepts_public(void)
{
    /* Public IPs and hostnames are allowed (no DNS resolution needed for
     * literal public addresses). */
    assert(mf_ai_rule_validate_url("http://8.8.8.8/x", 100));
    assert(mf_ai_rule_validate_url("https://1.1.1.1/", 100));
    assert(mf_ai_rule_validate_url("https://93.184.216.34/path?q=1", 100));

    /* Over-length URLs are rejected against an in-range max_len. Note that a
     * max_len of 0 or >4200 is reset to the 4200 cap rather than used as-is,
     * so only a bounded max_len below the URL length triggers rejection.
     * (Build the long path with an explicit loop: %.*s precision is capped by
     * the source string length, not padded.) */
    char* big = (char*)malloc(5000);
    assert(big != NULL);
    snprintf(big, 5000, "http://8.8.8.8/");
    size_t blen = strlen(big);
    for (int i = 0; i < 4900; i++) {
        big[blen + i] = 'a';
    }
    big[blen + 4900] = '\0';
    assert(strlen(big) == 4915);
    assert(!mf_ai_rule_validate_url(big, 1000)); /* 1000 < 4915 */
    assert(!mf_ai_rule_validate_url(big, 0));    /* 0 resets to 4200 cap; still < 4915 */
    free(big);
}

int
main(void)
{
    test_validate_session_title();
    test_clamp_context_size();
    test_token_cost();
    test_token_cost_ex_cached();
    test_cached_input_multiplier();
    test_model_prices();
    test_is_safe_provider();
    test_validate_url_rejects_internal();
    test_validate_url_accepts_public();
    printf("PASS test_ai_rules_units\n");
    return 0;
}