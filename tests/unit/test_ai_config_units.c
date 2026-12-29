/**
 * @file test_ai_config_units.c
 * @brief Direct unit tests for the AI config JSON loader and vector config
 *        resolution in src/common/ai_config.c. ai.json is user-controlled
 *        configuration that decides provider routing, API keys and the
 *        vector store; parse regressions can silently misroute requests or
 *        drop credentials, so the field mapping, clamping and env-override
 *        precedence are pinned here.
 */
#include "common/ai_config.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
clear_vector_env(void)
{
    unsetenv("PICO_AGENT_VECTOR_DRIVER");
    unsetenv("PICO_AGENT_VECTOR_ENDPOINT");
    unsetenv("PICO_AGENT_VECTOR_API_KEY");
    unsetenv("PICO_AGENT_VECTOR_COLLECTION");
    unsetenv("PICO_AGENT_EMBEDDING_PROVIDER");
    unsetenv("PICO_AGENT_EMBEDDING_BASE_URL");
    unsetenv("PICO_AGENT_EMBEDDING_API_KEY");
    unsetenv("PICO_AGENT_EMBEDDING_MODEL");
    unsetenv("PICO_AGENT_EMBEDDING_DIM");
}

static void
test_load_json_invalid(void)
{
    ai_config_t cfg;
    memset(&cfg, 0xAA, sizeof(cfg)); /* poison to catch missing init */
    assert(ai_config_load_json(NULL, &cfg) == -1);
    assert(ai_config_load_json("", &cfg) == -1);
    assert(ai_config_load_json("not json at all", &cfg) == -1);
    /* Non-object root parses but yields defaults. */
    assert(ai_config_load_json("[1,2,3]", &cfg) == 0);
    ai_config_free(&cfg);
}

static void
test_load_json_providers(void)
{
    ai_config_t cfg;
    const char* json =
        "{\"default_provider\":\"openai\",\"default_model\":\"gpt-5\","
        "\"context_size\":30,\"system_prompt\":\"be nice\",\"privacy_mode\":\"strict\","
        "\"providers\":["
        " {\"id\":\"openai\",\"name\":\"OpenAI\",\"driver\":\"openai\","
        "  \"api_key\":\"sk-1\",\"base_url\":\"https://api.openai.com/v1\","
        "  \"models\":[\"gpt-5\",\"gpt-4o\"],\"price_input\":1.25,\"price_output\":10.0},"
        " {\"id\":\"ollama\",\"models\":[\"llama3\"]}"
        "]}";
    assert(ai_config_load_json(json, &cfg) == 0);
    assert(cfg.provider_count == 2);
    assert(strcmp(cfg.default_provider, "openai") == 0);
    assert(strcmp(cfg.default_model, "gpt-5") == 0);
    assert(cfg.context_size == 30);
    assert(strcmp(cfg.system_prompt, "be nice") == 0);
    assert(strcmp(cfg.privacy_mode, "strict") == 0);

    ai_provider_t* openai = ai_config_find_provider(&cfg, "openai");
    assert(openai != NULL);
    assert(strcmp(openai->driver, "openai") == 0);
    assert(strcmp(openai->api_key, "sk-1") == 0);
    assert(openai->model_count == 2);
    assert(openai->models && strcmp(openai->models[0], "gpt-5") == 0);
    assert(openai->models && strcmp(openai->models[1], "gpt-4o") == 0);
    assert(openai->price_input > 1.24 && openai->price_input < 1.26);
    assert(openai->price_output > 9.9 && openai->price_output < 10.1);

    /* The second provider has only id + models; the rest default empty. */
    ai_provider_t* ollama = ai_config_find_provider(&cfg, "ollama");
    assert(ollama != NULL);
    assert(ollama->driver[0] == '\0');
    assert(ollama->api_key[0] == '\0');
    assert(ollama->model_count == 1);
    assert(ollama->price_input == 0.0);

    /* Unknown provider lookup. */
    assert(ai_config_find_provider(&cfg, "missing") == NULL);
    assert(ai_config_find_provider(&cfg, NULL) == NULL);
    assert(ai_config_find_provider(&cfg, "") == NULL);

    /* Default provider resolves through the list. */
    assert(ai_config_default_provider(&cfg) == openai);

    ai_config_free(&cfg);
}

static void
test_load_json_clamps_and_defaults(void)
{
    ai_config_t cfg;
    /* context_size below the floor clamps to 20; missing fields get defaults. */
    assert(ai_config_load_json("{\"context_size\":2}", &cfg) == 0);
    assert(cfg.context_size == 20);
    assert(strcmp(cfg.privacy_mode, "full") == 0);
    assert(strcmp(cfg.vector.driver, "none") == 0);
    assert(strcmp(cfg.vector.collection, "pico_agent_memories") == 0);
    assert(ai_config_default_provider(&cfg) == NULL);
    ai_config_free(&cfg);

    /* A valid context_size is kept. */
    assert(ai_config_load_json("{\"context_size\":50}", &cfg) == 0);
    assert(cfg.context_size == 50);
    ai_config_free(&cfg);
}

static void
test_load_json_vector_block(void)
{
    ai_config_t cfg;
    const char* json =
        "{\"vector\":{\"driver\":\"qdrant\",\"endpoint\":\"http://qdrant:6333\","
        "\"api_key\":\"vkey\",\"collection\":\"mem\",\"embedding_provider\":\"openai\","
        "\"embedding_base_url\":\"http://emb:11434\",\"embedding_api_key\":\"ek\","
        "\"embedding_model\":\"bge-m3\",\"embedding_dim\":1024}}";
    assert(ai_config_load_json(json, &cfg) == 0);
    assert(strcmp(cfg.vector.driver, "qdrant") == 0);
    assert(strcmp(cfg.vector.endpoint, "http://qdrant:6333") == 0);
    assert(strcmp(cfg.vector.api_key, "vkey") == 0);
    assert(strcmp(cfg.vector.collection, "mem") == 0);
    assert(strcmp(cfg.vector.embedding_provider, "openai") == 0);
    assert(strcmp(cfg.vector.embedding_model, "bge-m3") == 0);
    assert(cfg.vector.embedding_dim == 1024);
    ai_config_free(&cfg);

    /* An unrecognized driver is rejected, keeping "none". */
    assert(ai_config_load_json("{\"vector\":{\"driver\":\"weaviate\"}}", &cfg) == 0);
    assert(strcmp(cfg.vector.driver, "none") == 0);
    ai_config_free(&cfg);

    /* A non-positive embedding_dim clamps to 0 (auto-detect). */
    assert(ai_config_load_json("{\"vector\":{\"driver\":\"qdrant\",\"embedding_dim\":-5}}", &cfg) == 0);
    assert(cfg.vector.embedding_dim == 0);
    ai_config_free(&cfg);
}

static void
test_vector_resolve_defaults(void)
{
    clear_vector_env();
    ai_vector_config_t out;
    memset(&out, 0xAA, sizeof(out));
    /* NULL base: zeroed then defaults applied. */
    ai_vector_config_resolve_effective(NULL, &out);
    assert(strcmp(out.driver, "none") == 0);
    assert(strcmp(out.collection, "pico_agent_memories") == 0);
    /* NULL out is a safe no-op. */
    ai_vector_config_resolve_effective(NULL, NULL);

    /* Base values are copied when set. */
    ai_vector_config_t base;
    memset(&base, 0, sizeof(base));
    snprintf(base.driver, sizeof(base.driver), "qdrant");
    snprintf(base.collection, sizeof(base.collection), "custom_col");
    ai_vector_config_resolve_effective(&base, &out);
    assert(strcmp(out.driver, "qdrant") == 0);
    assert(strcmp(out.collection, "custom_col") == 0);
    clear_vector_env();
}

static void
test_vector_resolve_env_override(void)
{
    clear_vector_env();
    ai_vector_config_t out;

    setenv("PICO_AGENT_VECTOR_DRIVER", "qdrant", 1);
    setenv("PICO_AGENT_VECTOR_ENDPOINT", "http://env-qdrant:6333", 1);
    setenv("PICO_AGENT_VECTOR_COLLECTION", "env_col", 1);
    setenv("PICO_AGENT_EMBEDDING_MODEL", "env-model", 1);
    setenv("PICO_AGENT_EMBEDDING_DIM", "768", 1);
    ai_vector_config_resolve_effective(NULL, &out);
    assert(strcmp(out.driver, "qdrant") == 0);
    assert(strcmp(out.endpoint, "http://env-qdrant:6333") == 0);
    assert(strcmp(out.collection, "env_col") == 0);
    assert(strcmp(out.embedding_model, "env-model") == 0);
    assert(out.embedding_dim == 768);
    clear_vector_env();

    /* A non-positive embedding dim env is ignored (keeps 0). */
    setenv("PICO_AGENT_EMBEDDING_DIM", "0", 1);
    ai_vector_config_resolve_effective(NULL, &out);
    assert(out.embedding_dim == 0);
    clear_vector_env();

    /* Env overrides beat the base config. */
    ai_vector_config_t base;
    memset(&base, 0, sizeof(base));
    snprintf(base.driver, sizeof(base.driver), "none");
    setenv("PICO_AGENT_VECTOR_DRIVER", "qdrant", 1);
    ai_vector_config_resolve_effective(&base, &out);
    assert(strcmp(out.driver, "qdrant") == 0);
    clear_vector_env();
}

int
main(void)
{
    test_load_json_invalid();
    test_load_json_providers();
    test_load_json_clamps_and_defaults();
    test_load_json_vector_block();
    test_vector_resolve_defaults();
    test_vector_resolve_env_override();
    printf("PASS test_ai_config_units\n");
    return 0;
}