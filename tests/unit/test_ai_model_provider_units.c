/**
 * @file test_ai_model_provider_units.c
 * @brief Direct unit tests for provider driver detection, model endpoints, API key resolution and local Ollama checks.
 */
#include "infrastructure/config/secret.h"
#include "services/ai/model/provider.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
test_driver_resolution(void)
{
    assert(ai_provider_normalize_driver(NULL) == NULL);
    assert(ai_provider_normalize_driver("") == NULL);
    assert(ai_provider_normalize_driver("bogus") == NULL);
    assert(strcmp(ai_provider_normalize_driver("OpenAI"), "openai") == 0);
    assert(strcmp(ai_provider_normalize_driver("responses"), "openai_responses") == 0);
    assert(strcmp(ai_provider_normalize_driver("openai_responses"), "openai_responses") == 0);
    assert(strcmp(ai_provider_normalize_driver("claude"), "anthropic") == 0);
    assert(strcmp(ai_provider_normalize_driver("GEMINI"), "gemini") == 0);
    assert(strcmp(ai_provider_normalize_driver("DashScope"), "dashscope") == 0);
    assert(strcmp(ai_provider_normalize_driver("Ollama"), "ollama") == 0);
    assert(strcmp(ai_provider_normalize_driver("AUTO"), "auto") == 0);

    assert(strcmp(ai_model_resolve_driver("ollama", NULL), "ollama") == 0);
    assert(strcmp(ai_model_resolve_driver("ollama-fast", NULL), "ollama") == 0);
    assert(strcmp(ai_model_resolve_driver("openai_responses", NULL), "openai_responses") == 0);
    assert(strcmp(ai_model_resolve_driver("claude-3", NULL), "anthropic") == 0);
    assert(strcmp(ai_model_resolve_driver("gemini-cloud", NULL), "gemini") == 0);
    assert(strcmp(ai_model_resolve_driver("dashscope-intl", NULL), "dashscope") == 0);
    assert(strcmp(ai_model_resolve_driver(NULL, "https://api.anthropic.com/v1"), "anthropic") == 0);
    assert(strcmp(ai_model_resolve_driver(NULL, "https://generativelanguage.googleapis.com/v1"),
                  "gemini") == 0);
    assert(strcmp(ai_model_resolve_driver(NULL, "https://dashscope.aliyuncs.com/compatible-mode"),
                  "dashscope") == 0);
    assert(strcmp(ai_model_resolve_driver(NULL, "https://api.openai.com/v1/responses/"),
                  "openai_responses") == 0);
    assert(strcmp(ai_model_resolve_driver("unknown", "https://api.example.com"), "openai") == 0);
    assert(strcmp(ai_model_resolve_driver(NULL, NULL), "openai") == 0);

    assert(strcmp(ai_model_resolve_driver_ex("anthropic", "ollama", NULL), "anthropic") == 0);
    assert(strcmp(ai_model_resolve_driver_ex("auto", "ollama", NULL), "ollama") == 0);
    assert(strcmp(ai_model_resolve_driver_ex(NULL, "gemini", NULL), "gemini") == 0);
    assert(strcmp(ai_model_resolve_driver_ex("bogus", "ollama", NULL), "ollama") == 0);

    assert(strcmp(ai_provider_resolve_driver(NULL), "openai") == 0);
    ai_provider_t p;
    memset(&p, 0, sizeof(p));
    strcpy(p.id, "claude-proxy");
    assert(strcmp(ai_provider_resolve_driver(&p), "anthropic") == 0);
    strcpy(p.driver, "responses");
    assert(strcmp(ai_provider_resolve_driver(&p), "openai_responses") == 0);
    printf("[PASS] provider normalize/infer/resolve driver precedence\n");
}

static void
test_find_provider_and_urls(void)
{
    ai_provider_t ps[2];
    memset(ps, 0, sizeof(ps));
    strcpy(ps[0].id, "first");
    strcpy(ps[1].id, "second");
    ai_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.providers = ps;
    cfg.provider_count = 2;
    strcpy(cfg.default_provider, "second");
    assert(ai_model_find_provider(&cfg, "first") == &ps[0]);
    assert(ai_model_find_provider(&cfg, NULL) == &ps[1]);
    assert(ai_model_find_provider(&cfg, "") == &ps[1]);
    assert(ai_model_find_provider(&cfg, "unknown") == &ps[0]);
    cfg.provider_count = 0;
    assert(ai_model_find_provider(&cfg, "first") == NULL);
    assert(ai_model_find_provider(NULL, "first") == NULL);

    char url[256];
    ai_provider_t p;
    memset(&p, 0, sizeof(p));
    strcpy(p.id, "openai-like");
    strcpy(p.base_url, "https://api.example.com/v1/");
    assert(ai_model_build_chat_url(NULL, url, sizeof(url)) == -1);
    assert(ai_model_build_chat_url(&p, NULL, sizeof(url)) == -1);
    assert(ai_model_build_chat_url(&p, url, 0) == -1);
    assert(ai_model_build_chat_url(&p, url, sizeof(url)) == 0);
    assert(strcmp(url, "https://api.example.com/v1/chat/completions") == 0);

    memset(&p, 0, sizeof(p));
    strcpy(p.driver, "anthropic");
    strcpy(p.base_url, "https://proxy.test/v1///");
    assert(ai_model_build_chat_url(&p, url, sizeof(url)) == 0);
    assert(strcmp(url, "https://proxy.test/v1/messages") == 0);
    p.base_url[0] = '\0';
    assert(ai_model_build_chat_url(&p, url, sizeof(url)) == 0);
    assert(strcmp(url, "https://api.anthropic.com/v1/messages") == 0);

    memset(&p, 0, sizeof(p));
    strcpy(p.driver, "responses");
    assert(ai_model_build_chat_url(&p, url, sizeof(url)) == 0);
    assert(strcmp(url, "https://api.openai.com/v1/responses") == 0);
    strcpy(p.base_url, "https://x.test/v1/responses/");
    assert(ai_model_build_chat_url(&p, url, sizeof(url)) == 0);
    assert(strcmp(url, "https://x.test/v1/responses") == 0);

    memset(&p, 0, sizeof(p));
    strcpy(p.id, "openai");
    strcpy(p.driver, "openai");
    strcpy(p.base_url, "https://x.test/v1/responses");
    assert(ai_model_build_chat_url(&p, url, sizeof(url)) == 0);
    assert(strcmp(url, "https://x.test/v1/responses/chat/completions") == 0);
    char tiny[8];
    assert(ai_model_build_chat_url(&p, tiny, sizeof(tiny)) == 0);
    assert(strlen(tiny) < sizeof(tiny));

    char msg[128];
    assert(ai_model_test_provider(NULL, "m", msg, sizeof(msg)) == -1);
    assert(strcmp(msg, "Provider is not configured") == 0);
    assert(ai_model_test_provider(NULL, "m", NULL, 0) == -1);
    memset(&p, 0, sizeof(p));
    strcpy(p.name, "Acme");
    assert(ai_model_test_provider(&p, "m", msg, sizeof(msg)) == 0);
    assert(strcmp(msg, "Provider configuration ready: Acme") == 0);
    printf("[PASS] provider lookup, chat URL construction and configuration test\n");
}

static void
test_api_key_resolution(void)
{
    config_secret_clear_test_overrides();
    char out[128];
    assert(ai_provider_resolve_api_key(NULL, NULL, 0) == -1);
    strcpy(out, "dirty");
    assert(ai_provider_resolve_api_key(NULL, out, sizeof(out)) == -1);
    assert(out[0] == '\0');

    ai_provider_t p;
    memset(&p, 0, sizeof(p));
    strcpy(p.api_key, "sk-literal");
    assert(ai_provider_resolve_api_key(&p, out, sizeof(out)) == 0);
    assert(strcmp(out, "sk-literal") == 0);

    strcpy(p.api_key, "${MY_TEST_PROVIDER_API_KEY}");
    config_secret_set_test_override("MY_TEST_PROVIDER_API_KEY", "sk-from-override");
    assert(ai_provider_resolve_api_key(&p, out, sizeof(out)) == 0);
    assert(strcmp(out, "sk-from-override") == 0);

    strcpy(p.api_key, "${MY_TEST_MISSING_PROVIDER_KEY}");
    config_secret_set_test_override("MY_TEST_MISSING_PROVIDER_KEY", "");
    strcpy(out, "dirty");
    assert(ai_provider_resolve_api_key(&p, out, sizeof(out)) == -1);
    assert(out[0] == '\0');

    strcpy(p.api_key, "${1BAD}");
    assert(ai_provider_resolve_api_key(&p, out, sizeof(out)) == 0);
    assert(strcmp(out, "${1BAD}") == 0);

    strcpy(p.api_key, "REPLACE_WITH_YOUR_API_KEY");
    config_secret_set_test_override("AI_API_KEY", "sk-global");
    assert(ai_provider_resolve_api_key(&p, out, sizeof(out)) == 0);
    assert(strcmp(out, "sk-global") == 0);

    p.api_key[0] = '\0';
    assert(ai_provider_resolve_api_key(&p, out, sizeof(out)) == 0);
    assert(strcmp(out, "sk-global") == 0);

    config_secret_set_test_override("AI_API_KEY", "");
    strcpy(out, "dirty");
    assert(ai_provider_resolve_api_key(&p, out, sizeof(out)) == -1);
    assert(out[0] == '\0');
    config_secret_clear_test_overrides();
    printf("[PASS] API key literal/env-reference/placeholder resolution and clearing\n");
}

static void
test_allow_local_and_ollama(void)
{
    config_secret_clear_test_overrides();
    ai_provider_set_local_runtime_default(false);
    config_secret_set_test_override("PICO_AGENT_AI_ALLOW_LOCAL", "");
    assert(!ai_provider_allow_local("openai"));
    ai_provider_set_local_runtime_default(true);
    assert(ai_provider_allow_local("openai"));
    assert(ai_provider_allow_local("ollama"));
    ai_provider_set_local_runtime_default(false);

    config_secret_set_test_override("PICO_AGENT_AI_ALLOW_LOCAL", "1");
    assert(ai_provider_allow_local("openai"));
    config_secret_set_test_override("PICO_AGENT_AI_ALLOW_LOCAL", "TRUE");
    assert(ai_provider_allow_local("openai"));
    config_secret_set_test_override("PICO_AGENT_AI_ALLOW_LOCAL", "0");
    ai_provider_set_local_runtime_default(true);
    assert(!ai_provider_allow_local("openai"));
    assert(ai_provider_allow_local("ollama"));
    config_secret_set_test_override("PICO_AGENT_AI_ALLOW_LOCAL", "false");
    assert(!ai_provider_allow_local("openai"));
    config_secret_set_test_override("PICO_AGENT_AI_ALLOW_LOCAL", "yes");
    assert(!ai_provider_allow_local("openai"));
    ai_provider_set_local_runtime_default(false);
    config_secret_set_test_override("PICO_AGENT_AI_ALLOW_LOCAL", "");
    config_secret_clear_test_overrides();

    assert(!ai_provider_is_local_ollama(NULL));
    ai_provider_t p;
    memset(&p, 0, sizeof(p));
    strcpy(p.id, "openai");
    strcpy(p.driver, "openai");
    strcpy(p.base_url, "http://localhost:11434");
    assert(!ai_provider_is_local_ollama(&p));

    memset(&p, 0, sizeof(p));
    strcpy(p.id, "ollama");
    assert(ai_provider_is_local_ollama(&p));
    strcpy(p.base_url, "http://localhost:11434");
    assert(ai_provider_is_local_ollama(&p));
    strcpy(p.base_url, "http://127.0.0.1:11434");
    assert(ai_provider_is_local_ollama(&p));
    strcpy(p.base_url, "http://[::1]:11434");
    assert(ai_provider_is_local_ollama(&p));
    strcpy(p.base_url, "http://ollama:11434");
    assert(ai_provider_is_local_ollama(&p));
    strcpy(p.base_url, "http://my-ollama");
    assert(ai_provider_is_local_ollama(&p));
    strcpy(p.base_url, "https://api.example.com");
    assert(!ai_provider_is_local_ollama(&p));
    strcpy(p.base_url, "http://user@localhost");
    assert(!ai_provider_is_local_ollama(&p));
    strcpy(p.base_url, "ftp://localhost");
    assert(!ai_provider_is_local_ollama(&p));
    strcpy(p.base_url, "http://");
    assert(!ai_provider_is_local_ollama(&p));

    memset(&p, 0, sizeof(p));
    strcpy(p.id, "custom");
    strcpy(p.driver, "ollama");
    assert(ai_provider_is_local_ollama(&p));
    strcpy(p.driver, "openai");
    strcpy(p.id, "ollama");
    assert(!ai_provider_is_local_ollama(&p));
    printf("[PASS] local runtime allow-list and Ollama host classification\n");
}

int
main(void)
{
    test_driver_resolution();
    test_find_provider_and_urls();
    test_api_key_resolution();
    test_allow_local_and_ollama();
    printf("ALL ai-model-provider tests PASSED\n");
    return 0;
}
