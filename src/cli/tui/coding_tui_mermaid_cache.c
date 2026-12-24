#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"

#include <stdlib.h>
#include <string.h>

#define TM_CACHE_CAP 24

typedef struct {
    bool                 valid;
    tm_cache_key_t       key;
    tui_mermaid_result_t result;
    uint64_t             last_use;
} tm_cache_entry_t;

static tm_cache_entry_t g_cache[TM_CACHE_CAP];
static uint64_t         g_clock;

void
tui_mermaid_result_free(tui_mermaid_result_t* r)
{
    if (!r) {
        return;
    }
    if (r->lines) {
        for (size_t i = 0; i < r->count; i++) {
            free(r->lines[i]);
        }
        free(r->lines);
    }
    memset(r, 0, sizeof(*r));
}

static bool
result_copy(tui_mermaid_result_t* dst, const tui_mermaid_result_t* src)
{
    memset(dst, 0, sizeof(*dst));
    if (!src || src->count == 0) {
        return false;
    }
    dst->lines = (char**)calloc(src->count, sizeof(char*));
    if (!dst->lines) {
        return false;
    }
    for (size_t i = 0; i < src->count; i++) {
        dst->lines[i] = strdup(src->lines[i] ? src->lines[i] : "");
        if (!dst->lines[i]) {
            dst->count = i;
            tui_mermaid_result_free(dst);
            return false;
        }
    }
    dst->count = src->count;
    memcpy(dst->type, src->type, sizeof(dst->type));
    dst->type[sizeof(dst->type) - 1] = '\0';
    return true;
}

static bool
key_equal(const tm_cache_key_t* a, const tm_cache_key_t* b)
{
    return a->src_hash == b->src_hash && a->src_len == b->src_len &&
           a->cols == b->cols && a->theme_hash == b->theme_hash &&
           a->version == b->version;
}

bool
tm_cache_lookup(const tm_cache_key_t* key, tui_mermaid_result_t* out)
{
    if (!key || !out) {
        return false;
    }
    for (size_t i = 0; i < TM_CACHE_CAP; i++) {
        if (!g_cache[i].valid || !key_equal(&g_cache[i].key, key)) {
            continue;
        }
        if (!result_copy(out, &g_cache[i].result)) {
            return false;
        }
        g_cache[i].last_use = ++g_clock;
        return true;
    }
    return false;
}

void
tm_cache_store(const tm_cache_key_t* key, const tui_mermaid_result_t* res)
{
    if (!key || !res || res->count == 0) {
        return;
    }
    size_t slot = TM_CACHE_CAP;
    for (size_t i = 0; i < TM_CACHE_CAP; i++) {
        if (g_cache[i].valid && key_equal(&g_cache[i].key, key)) {
            slot = i;
            break;
        }
        if (!g_cache[i].valid && slot == TM_CACHE_CAP) {
            slot = i;
        }
    }
    if (slot == TM_CACHE_CAP) {
        slot = 0;
        for (size_t i = 1; i < TM_CACHE_CAP; i++) {
            if (g_cache[i].last_use < g_cache[slot].last_use) {
                slot = i;
            }
        }
    }
    tui_mermaid_result_t copy = {0};
    if (!result_copy(&copy, res)) {
        return;
    }
    tui_mermaid_result_free(&g_cache[slot].result);
    g_cache[slot].valid = true;
    g_cache[slot].key = *key;
    g_cache[slot].result = copy;
    g_cache[slot].last_use = ++g_clock;
}
