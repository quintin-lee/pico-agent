#include "services/ai/coding/hooks/coding_plugin_hooks_priv.h"

#include "csilk/csilk.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

bool
coding_plugin_hook_event_canonical(const char* raw, char* out, size_t cap)
{
    static const char* const k_snake[13] = {
        "pre_tool_use", "post_tool_use", "stop", "pre_compact", "post_compact",
        "session_start", "session_end", "user_prompt_submit",
        "subagent_start", "subagent_stop", "permission_request",
        "notification", "elicitation"};
    static const char* const k_pascal[13] = {
        "PreToolUse", "PostToolUse", "Stop", "PreCompact", "PostCompact",
        "SessionStart", "SessionEnd", "UserPromptSubmit",
        "SubagentStart", "SubagentStop", "PermissionRequest",
        "Notification", "Elicitation"};
    if (!raw || !raw[0] || !out || cap == 0) {
        return false;
    }
    for (size_t i = 0; i < 13; i++) {
        if (strcmp(raw, k_snake[i]) == 0 || strcmp(raw, k_pascal[i]) == 0) {
            snprintf(out, cap, "%s", k_snake[i]);
            return true;
        }
    }
    for (const char* p = raw; *p; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '-')) {
            return false;
        }
    }
    size_t n = strlen(raw);
    if (n >= cap) {
        return false;
    }
    memcpy(out, raw, n + 1);
    return true;
}

bool
coding_plugin_hook_id(const char* plugin, const char* marketplace, char* out, size_t cap)
{
    if (!plugin || !plugin[0] || !out || cap == 0) {
        return false;
    }
    const char* mkt = (marketplace && marketplace[0]) ? marketplace : "local";
    int         n = snprintf(out, cap, "%s@%s", plugin, mkt);
    return n > 0 && (size_t)n < cap;
}

static void
hash_u64_le(csilk_sha256_ctx* ctx, uint64_t v)
{
    uint8_t b[8];
    for (int i = 0; i < 8; i++) {
        b[i] = (uint8_t)(v & 0xFFu);
        v >>= 8;
    }
    csilk_sha256_update(ctx, b, sizeof(b));
}

static void
hash_field(csilk_sha256_ctx* ctx, const char* s)
{
    size_t n = s ? strlen(s) : 0;
    hash_u64_le(ctx, (uint64_t)n);
    if (n > 0) {
        csilk_sha256_update(ctx, (const uint8_t*)s, n);
    }
}

static const coding_plugin_hook_t* g_sort_hooks;

static int
cmp_hook(const void* a, const void* b)
{
    size_t                      ia = *(const size_t*)a;
    size_t                      ib = *(const size_t*)b;
    const coding_plugin_hook_t* ha = &g_sort_hooks[ia];
    const coding_plugin_hook_t* hb = &g_sort_hooks[ib];
    int                         r = strcmp(ha->event, hb->event);
    if (r != 0) {
        return r;
    }
    r = strcmp(ha->matcher, hb->matcher);
    if (r != 0) {
        return r;
    }
    return strcmp(ha->command, hb->command);
}

char*
coding_plugin_hook_set_hash(const coding_plugin_hook_t* hooks, size_t n)
{
    csilk_sha256_ctx ctx;
    csilk_sha256_init(&ctx);
    if (hooks && n > 0) {
        size_t* idx = (size_t*)malloc(n * sizeof(size_t));
        if (!idx) {
            return NULL;
        }
        for (size_t i = 0; i < n; i++) {
            idx[i] = i;
        }
        g_sort_hooks = hooks;
        qsort(idx, n, sizeof(size_t), cmp_hook);
        for (size_t i = 0; i < n; i++) {
            const coding_plugin_hook_t* h = &hooks[idx[i]];
            hash_field(&ctx, h->event);
            hash_field(&ctx, h->matcher);
            hash_field(&ctx, h->command);
        }
        free(idx);
    }
    uint8_t digest[32];
    csilk_sha256_final(&ctx, digest);
    static const char hex[] = "0123456789abcdef";
    char*             out = (char*)malloc(65);
    if (!out) {
        return NULL;
    }
    for (size_t i = 0; i < 32; i++) {
        out[i * 2] = hex[(digest[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    out[64] = '\0';
    return out;
}

void
coding_plugin_hook_list_free(coding_plugin_hook_list_t* list)
{
    if (!list) {
        return;
    }
    free(list->items);
    memset(list, 0, sizeof(*list));
}

void
coding_plugin_hook_list_append_unique(coding_plugin_hook_list_t* list,
                                      const coding_plugin_hook_t* h)
{
    if (!list || !h || !h->event[0] || !h->command[0]) {
        return;
    }
    for (size_t i = 0; i < list->count; i++) {
        const coding_plugin_hook_t* e = &list->items[i];
        if (strcmp(e->event, h->event) == 0 && strcmp(e->matcher, h->matcher) == 0 &&
            strcmp(e->command, h->command) == 0) {
            return;
        }
    }
    if (list->count == list->cap) {
        size_t                ncap = list->cap ? list->cap * 2 : 8;
        coding_plugin_hook_t* ni =
            (coding_plugin_hook_t*)realloc(list->items, ncap * sizeof(*ni));
        if (!ni) {
            return;
        }
        list->items = ni;
        list->cap = ncap;
    }
    list->items[list->count++] = *h;
}
