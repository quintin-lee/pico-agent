/**
 * @file test_provider_pure_units.c
 * @brief Direct unit tests for the pure provider/driver resolution logic in
 *        src/services/ai/model/provider.c: driver normalization, provider-id
 *        and base-URL inference, chat URL construction, provider lookup, and
 *        ${ENV_VAR} api_key reference parsing. Driver misresolution would
 *        send requests to the wrong wire protocol, so these branches are
 *        security- and correctness-relevant.
 */
#include "services/ai/model/provider.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void
test_normalize_driver(void)
{
    assert(ai_provider_normalize_driver(NULL) == NULL);
    assert(ai_provider_normalize_driver("") == NULL);
    assert(strcmp(ai_provider_normalize_driver("openai"), "openai") == 0);
    assert(strcmp(ai_provider_normalize_driver("OPENAI"), "openai") == 0);
    assert(strcmp(ai_provider_normalize_driver("openai_responses"), "openai_responses") == 0);
    assert(strcmp(ai_provider_normalize_driver("responses"), "openai_responses") == 0);
    assert(strcmp(ai_provider_normalize_driver("anthropic"), "anthropic") == 0);
    assert(strcmp(ai_provider_normalize_driver("claude"), "anthropic") == 0);
    assert(strcmp(ai_provider_normalize_driver("gemini"), "gemini") == 0);
    assert(strcmp(ai_provider_normalize_driver("dashscope"), "dashscope") == 0);
    assert(strcmp(ai_provider_normalize_driver("ollama"), "ollama") == 0);
    assert(strcmp(ai_provider_normalize_driver("auto"), "auto") == 0);
    /* Unknown drivers normalize to NULL (-> inference). */
    assert(ai_provider_normalize_driver("mystery-driver") == NULL);
}

static void
test_resolve_driver_by_provider_id(void)
{
    assert(strcmp(ai_model_resolve_driver("ollama", NULL), "ollama") == 0);
    assert(strcmp(ai_model_resolve_driver("ollama-local", NULL), "ollama") == 0);
    assert(strcmp(ai_model_resolve_driver("ollama_local", NULL), "ollama") == 0);
    assert(strcmp(ai_model_resolve_driver("responses", NULL), "openai_responses") == 0);
    assert(strcmp(ai_model_resolve_driver("claude", NULL), "anthropic") == 0);
    assert(strcmp(ai_model_resolve_driver("claude-sonnet", NULL), "anthropic") == 0);
    assert(strcmp(ai_model_resolve_driver("anthropic-eu", NULL), "anthropic") == 0);
    assert(strcmp(ai_model_resolve_driver("gemini", NULL), "gemini") == 0);
    assert(strcmp(ai_model_resolve_driver("gemini-pro", NULL), "gemini") == 0);
    assert(strcmp(ai_model_resolve_driver("dashscope", NULL), "dashscope") == 0);
    /* Unknown provider id falls back to openai. */
    assert(strcmp(ai_model_resolve_driver("mystery", NULL), "openai") == 0);
    assert(strcmp(ai_model_resolve_driver(NULL, NULL), "openai") == 0);
}

static void
test_resolve_driver_by_base_url(void)
{
    assert(strcmp(ai_model_resolve_driver(NULL, "https://api.anthropic.com/v1"), "anthropic") == 0);
    assert(strcmp(ai_model_resolve_driver(NULL, "https://generativelanguage.googleapis.com/x"),
                  "gemini") == 0);
    assert(strcmp(ai_model_resolve_driver(NULL, "https://dashscope.aliyuncs.com/compatible"),
                  "dashscope") == 0);
    /* A base URL ending in /responses implies the responses driver. */
    assert(strcmp(ai_model_resolve_driver(NULL, "https://api.example.com/responses"),
                  "openai_responses") == 0);
    /* Trailing slashes must not defeat the /responses suffix check. */
    assert(strcmp(ai_model_resolve_driver(NULL, "https://api.example.com/responses///"),
                  "openai_responses") == 0);
    /* Generic base URL defaults to openai. */
    assert(strcmp(ai_model_resolve_driver(NULL, "https://api.openai.com/v1"), "openai") == 0);
    assert(strcmp(ai_model_resolve_driver(NULL, ""), "openai") == 0);
}

static void
test_resolve_driver_ex(void)
{
    /* An explicit driver wins over inference. */
    assert(strcmp(ai_model_resolve_driver_ex("gemini", "ollama",
                                             "https://api.anthropic.com"), "gemini") == 0);
    /* "auto" and NULL both fall through to inference. */
    assert(strcmp(ai_model_resolve_driver_ex("auto", "claude", NULL), "anthropic") == 0);
    assert(strcmp(ai_model_resolve_driver_ex(NULL, "ollama-x", NULL), "ollama") == 0);
    /* Unknown explicit driver also falls through. */
    assert(strcmp(ai_model_resolve_driver_ex("bogus", "gemini", NULL), "gemini") == 0);
}

static void
test_build_chat_url(void)
{
    char url[512];
    ai_provider_t p;
    memset(&p, 0, sizeof(p));

    /* OpenAI default base + endpoint. */
    snprintf(p.driver, sizeof(p.driver), "openai");
    p.base_url[0] = '\0';
    assert(ai_model_build_chat_url(&p, url, sizeof(url)) == 0);
    assert(strcmp(url, "https://api.openai.com/v1/chat/completions") == 0);

    /* Anthropic default base + messages endpoint. */
    snprintf(p.driver, sizeof(p.driver), "anthropic");
    assert(ai_model_build_chat_url(&p, url, sizeof(url)) == 0);
    assert(strcmp(url, "https://api.anthropic.com/v1/messages") == 0);

    /* Custom base with trailing slashes is normalized. */
    snprintf(p.driver, sizeof(p.driver), "openai");
    snprintf(p.base_url, sizeof(p.base_url), "https://proxy.example.com/v1///");
    assert(ai_model_build_chat_url(&p, url, sizeof(url)) == 0);
    assert(strcmp(url, "https://proxy.example.com/v1/chat/completions") == 0);

    /* Responses driver with a /responses base keeps the base as-is. */
    snprintf(p.driver, sizeof(p.driver), "openai_responses");
    snprintf(p.base_url, sizeof(p.base_url), "https://api.example.com/responses");
    assert(ai_model_build_chat_url(&p, url, sizeof(url)) == 0);
    assert(strcmp(url, "https://api.example.com/responses") == 0);

    /* Responses driver without /responses suffix appends the endpoint. */
    snprintf(p.base_url, sizeof(p.base_url), "https://api.example.com/v1");
    assert(ai_model_build_chat_url(&p, url, sizeof(url)) == 0);
    assert(strcmp(url, "https://api.example.com/v1/responses") == 0);

    /* NULL provider / buffer are errors, never crashes. */
    assert(ai_model_build_chat_url(NULL, url, sizeof(url)) == -1);
    assert(ai_model_build_chat_url(&p, NULL, 10) == -1);
    assert(ai_model_build_chat_url(&p, url, 0) == -1);
}

static void
test_find_provider(void)
{
    ai_provider_t providers[2];
    memset(providers, 0, sizeof(providers));
    snprintf(providers[0].id, sizeof(providers[0].id), "primary");
    snprintf(providers[1].id, sizeof(providers[1].id), "secondary");
    ai_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.providers = providers;
    cfg.provider_count = 2;
    snprintf(cfg.default_provider, sizeof(cfg.default_provider), "primary");

    assert(ai_model_find_provider(&cfg, "secondary") == &providers[1]);
    /* Empty provider_id resolves to the default. */
    assert(ai_model_find_provider(&cfg, "") == &providers[0]);
    assert(ai_model_find_provider(&cfg, NULL) == &providers[0]);
    /* Unknown id falls back to the first provider. */
    assert(ai_model_find_provider(&cfg, "missing") == &providers[0]);
    /* Degenerate configs are safe. */
    assert(ai_model_find_provider(NULL, "x") == NULL);
    ai_config_t empty = {0};
    assert(ai_model_find_provider(&empty, "x") == NULL);
}

static void
test_resolve_api_key(void)
{
    char buf[256];
    ai_provider_t p;
    memset(&p, 0, sizeof(p));

    /* NULL provider is an error. */
    assert(ai_provider_resolve_api_key(NULL, buf, sizeof(buf)) == -1);
    assert(buf[0] == '\0');

    /* Plaintext key is passed through. */
    snprintf(p.api_key, sizeof(p.api_key), "sk-plaintext-key");
    assert(ai_provider_resolve_api_key(&p, buf, sizeof(buf)) == 0);
    assert(strcmp(buf, "sk-plaintext-key") == 0);

    /* The shipped placeholder is treated as "not configured". */
    snprintf(p.api_key, sizeof(p.api_key), "REPLACE_WITH_YOUR_API_KEY");
    unsetenv("AI_API_KEY");
    assert(ai_provider_resolve_api_key(&p, buf, sizeof(buf)) == -1);

    /* Empty key falls back to AI_API_KEY. */
    p.api_key[0] = '\0';
    setenv("AI_API_KEY", "sk-from-env", 1);
    assert(ai_provider_resolve_api_key(&p, buf, sizeof(buf)) == 0);
    assert(strcmp(buf, "sk-from-env") == 0);
    unsetenv("AI_API_KEY");

    /* ${ENV_VAR} references resolve through the secret store; a missing
     * variable must fail cleanly (and not leak a partial value). */
    snprintf(p.api_key, sizeof(p.api_key), "${PICO_TEST_MISSING_VAR_XYZ}");
    unsetenv("PICO_TEST_MISSING_VAR_XYZ");
    assert(ai_provider_resolve_api_key(&p, buf, sizeof(buf)) == -1);
    assert(buf[0] == '\0');

    /* Malformed env references are not resolved as env names; the current
     * contract falls back to returning the literal string (documented here
     * so a future hardening change is a deliberate test update). */
    snprintf(p.api_key, sizeof(p.api_key), "${9bad}");
    assert(ai_provider_resolve_api_key(&p, buf, sizeof(buf)) == 0);
    assert(strcmp(buf, "${9bad}") == 0);
    snprintf(p.api_key, sizeof(p.api_key), "${trailing}suffix");
    assert(ai_provider_resolve_api_key(&p, buf, sizeof(buf)) == 0);
    assert(strcmp(buf, "${trailing}suffix") == 0);
    snprintf(p.api_key, sizeof(p.api_key), "${unclosed");
    assert(ai_provider_resolve_api_key(&p, buf, sizeof(buf)) == 0);
    assert(strcmp(buf, "${unclosed") == 0);
}

static void
test_test_provider(void)
{
    char msg[256];
    ai_provider_t p;
    memset(&p, 0, sizeof(p));
    snprintf(p.name, sizeof(p.name), "testprov");
    assert(ai_model_test_provider(&p, "m", msg, sizeof(msg)) == 0);
    assert(strstr(msg, "testprov") != NULL);
    assert(ai_model_test_provider(NULL, "m", msg, sizeof(msg)) == -1);
    assert(strstr(msg, "not configured") != NULL);
}

int
main(void)
{
    test_normalize_driver();
    test_resolve_driver_by_provider_id();
    test_resolve_driver_by_base_url();
    test_resolve_driver_ex();
    test_build_chat_url();
    test_find_provider();
    test_resolve_api_key();
    test_test_provider();
    printf("PASS test_provider_pure_units\n");
    return 0;
}