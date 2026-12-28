/**
 * @file test_ai_embedding_cache_units.c
 * @brief Direct unit tests for the in-process embedding LRU cache and endpoint circuit breaker.
 */
#include "services/ai/memory/embedding_cache.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_cache_store_lookup_and_isolation(void)
{
    ai_embedding_endpoint_t ep = {0};
    strcpy(ep.base_url, "http://embed.local/v1");
    strcpy(ep.model, "test-embed");

    ai_embedding_cache_reset();
    float* out = (float*)0x1;
    size_t dim = 99;
    assert(!ai_embedding_cache_lookup(&ep, "query", "hello", &out, &dim));
    assert(out == NULL && dim == 0);

    float vec[2] = {1.5f, -2.5f};
    ai_embedding_cache_store(&ep, "query", "hello", vec, 2);
    out = NULL;
    dim = 0;
    assert(ai_embedding_cache_lookup(&ep, "query", "hello", &out, &dim));
    assert(dim == 2 && out != NULL);
    assert(out[0] == 1.5f && out[1] == -2.5f);
    out[0] = 99.0f;
    free(out);

    out = NULL;
    dim = 0;
    assert(ai_embedding_cache_lookup(&ep, NULL, "hello", &out, &dim));
    assert(dim == 2 && out[0] == 1.5f && out[1] == -2.5f);
    free(out);

    assert(!ai_embedding_cache_lookup(&ep, "passage", "hello", &out, &dim));
    assert(out == NULL && dim == 0);
    assert(!ai_embedding_cache_lookup(&ep, "query", "world", &out, &dim));

    ai_embedding_endpoint_t ep_model = ep;
    strcpy(ep_model.model, "other-model");
    assert(!ai_embedding_cache_lookup(&ep_model, "query", "hello", &out, &dim));
    ai_embedding_endpoint_t ep_url = ep;
    strcpy(ep_url.base_url, "http://other.local/v1");
    assert(!ai_embedding_cache_lookup(&ep_url, "query", "hello", &out, &dim));

    float vec2[2] = {7.0f, 8.0f};
    ai_embedding_cache_store(&ep, NULL, "hello", vec2, 2);
    assert(ai_embedding_cache_lookup(&ep, "query", "hello", &out, &dim));
    assert(dim == 2 && out[0] == 7.0f && out[1] == 8.0f);
    free(out);

    ai_embedding_cache_store(&ep, "query", NULL, vec, 2);
    ai_embedding_cache_store(&ep, "query", "", vec, 2);
    ai_embedding_cache_store(&ep, "query", "bad-vector", NULL, 2);
    ai_embedding_cache_store(&ep, "query", "zero-dim", vec, 0);
    float big[8193] = {0};
    ai_embedding_cache_store(&ep, "query", "too-big", big, 8193);
    assert(!ai_embedding_cache_lookup(&ep, "query", "too-big", &out, &dim));
    ai_embedding_cache_store(&ep, "query", "max-dim", big, 8192);
    assert(ai_embedding_cache_lookup(&ep, "query", "max-dim", &out, &dim));
    assert(dim == 8192);
    free(out);
    assert(!ai_embedding_cache_lookup(NULL, "query", "hello", &out, &dim));
    assert(!ai_embedding_cache_lookup(&ep, "query", "hello", NULL, &dim));
    assert(!ai_embedding_cache_lookup(&ep, "query", "hello", &out, NULL));

    ai_embedding_cache_reset();
    assert(!ai_embedding_cache_lookup(&ep, "query", "hello", &out, &dim));
    printf("[PASS] embedding cache hit/copy/isolation, key separation and validation\n");
}

static void
test_cache_capacity_and_reset(void)
{
    ai_embedding_endpoint_t ep = {0};
    strcpy(ep.base_url, "http://embed.local/v1");
    strcpy(ep.model, "test-embed");
    ai_embedding_cache_reset();

    char text[32];
    for (int i = 0; i < 257; ++i) {
        snprintf(text, sizeof(text), "text-%d", i);
        float v = (float)i;
        ai_embedding_cache_store(&ep, "query", text, &v, 1);
    }
    float* out = NULL;
    size_t dim = 0;
    assert(!ai_embedding_cache_lookup(&ep, "query", "text-0", &out, &dim));
    assert(ai_embedding_cache_lookup(&ep, "query", "text-1", &out, &dim));
    assert(dim == 1 && out[0] == 1.0f);
    free(out);
    assert(ai_embedding_cache_lookup(&ep, "query", "text-256", &out, &dim));
    assert(dim == 1 && out[0] == 256.0f);
    free(out);
    ai_embedding_cache_reset();
    assert(!ai_embedding_cache_lookup(&ep, "query", "text-256", &out, &dim));
    printf("[PASS] embedding cache 256-slot eviction and reset\n");
}

static void
test_circuit_breaker(void)
{
    ai_embedding_endpoint_t ep = {0};
    strcpy(ep.base_url, "http://embed.local/v1");
    strcpy(ep.model, "model-a");
    ai_embedding_endpoint_t ep2 = ep;
    strcpy(ep2.model, "model-b");

    ai_embedding_cache_reset();
    assert(!ai_embedding_cb_allow(NULL));
    assert(ai_embedding_cb_allow(&ep));
    assert(ai_embedding_cb_allow(&ep2));
    ai_embedding_cb_record_failure(NULL);
    ai_embedding_cb_record_success(NULL);

    ai_embedding_cb_record_failure(&ep);
    ai_embedding_cb_record_failure(&ep);
    assert(ai_embedding_cb_allow(&ep));
    ai_embedding_cb_record_failure(&ep);
    assert(!ai_embedding_cb_allow(&ep));
    assert(ai_embedding_cb_allow(&ep2));

    ai_embedding_cb_record_success(&ep);
    assert(ai_embedding_cb_allow(&ep));
    ai_embedding_cb_record_failure(&ep);
    ai_embedding_cb_record_failure(&ep);
    assert(ai_embedding_cb_allow(&ep));
    ai_embedding_cb_record_failure(&ep);
    assert(!ai_embedding_cb_allow(&ep));

    ai_embedding_cache_reset();
    assert(ai_embedding_cb_allow(&ep));
    ai_embedding_cb_record_success(&ep2);
    assert(ai_embedding_cb_allow(&ep2));
    printf("[PASS] embedding circuit breaker threshold, reset and per-endpoint isolation\n");
}

int
main(void)
{
    test_cache_store_lookup_and_isolation();
    test_cache_capacity_and_reset();
    test_circuit_breaker();
    printf("ALL ai-embedding-cache tests PASSED\n");
    return 0;
}
