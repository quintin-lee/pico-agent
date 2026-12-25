#include "services/ai/coding/mcp/coding_local_mcp_pool_priv.h"
#include "services/ai/tools/mcp/mcp_stdio_pool.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static atomic_bool s_mcp_pool_enabled = true;

void
coding_local_mcp_set_pool_enabled(bool enabled)
{
    atomic_store(&s_mcp_pool_enabled, enabled);
    if (!enabled) {
        (void)mf_mcp_stdio_pool_shutdown();
    }
}

bool
coding_local_mcp_is_pool_enabled(void)
{
    return atomic_load(&s_mcp_pool_enabled);
}

int64_t
coding_lmcp_pool_server_id(const mf_mcp_server_t* srv)
{
    uint64_t    h = 1469598103934665603ULL;
    const char* parts[4] = {
        srv ? srv->name : "",
        srv ? srv->command : "",
        srv ? srv->args_json : "",
        srv ? srv->env_json : "",
    };
    for (int i = 0; i < 4; i++) {
        const unsigned char* p = (const unsigned char*)(parts[i] ? parts[i] : "");
        while (*p) {
            h ^= *p++;
            h *= 1099511628211ULL;
        }
        h ^= 0x1f;
        h *= 1099511628211ULL;
    }
    return (int64_t)((h & 0x7FFFFFFFFFFFFFFFULL) | 1ULL);
}

static bool
local_mcp_is_valid_fn_char(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '-';
}

void
coding_lmcp_sanitize_segment(const char* src, char* dst, size_t dst_cap, const char* fallback)
{
    if (!dst || dst_cap == 0) {
        return;
    }
    const char* raw = (src && src[0]) ? src : (fallback ? fallback : "item");
    size_t      di = 0;
    for (const char* p = raw; *p && di + 1 < dst_cap; p++) {
        unsigned char c = (unsigned char)*p;
        dst[di++] = local_mcp_is_valid_fn_char(c) ? (char)c : '_';
    }
    if (di == 0 && fallback) {
        snprintf(dst, dst_cap, "%s", fallback);
        return;
    }
    dst[di] = '\0';
}

static uint32_t
local_mcp_fnv1a_32_pair(const char* a, const char* b)
{
    uint32_t    h = 2166136261U;
    const char* parts[2] = {a ? a : "", b ? b : ""};
    for (int i = 0; i < 2; i++) {
        const unsigned char* p = (const unsigned char*)parts[i];
        while (*p) {
            h ^= *p++;
            h *= 16777619U;
        }
        if (i == 0) {
            h ^= 0x1fU;
            h *= 16777619U;
        }
    }
    return h;
}

void
coding_lmcp_pool_priv_format_llm_name(const char* server_name,
                                      const char* tool_name,
                                      bool        force_hash,
                                      unsigned    collision_seq,
                                      char*       out,
                                      size_t      out_cap)
{
    if (!out || out_cap == 0) {
        return;
    }
    char s_san[128];
    char t_san[128];
    coding_lmcp_sanitize_segment(server_name, s_san, sizeof(s_san), "server");
    coding_lmcp_sanitize_segment(tool_name, t_san, sizeof(t_san), "tool");

    char full[320];
    int  n = snprintf(full, sizeof(full), "mcp_local__%s__%s", s_san, t_san);
    if (n < 0) {
        out[0] = '\0';
        return;
    }
    size_t full_len = (size_t)n < sizeof(full) ? (size_t)n : sizeof(full) - 1;
    size_t max_len = LOCAL_MCP_LLM_TOOL_NAME_MAX;
    if (out_cap - 1 < max_len) {
        max_len = out_cap - 1;
    }
    if (!force_hash && collision_seq == 0 && full_len <= max_len) {
        memcpy(out, full, full_len);
        out[full_len] = '\0';
        return;
    }

    uint32_t h = local_mcp_fnv1a_32_pair(server_name, tool_name);
    char     suffix[24];
    int      sn = (collision_seq == 0) ? snprintf(suffix, sizeof(suffix), "_%08x", h)
                                       : snprintf(suffix, sizeof(suffix), "_%08x_%u", h, collision_seq);
    size_t   slen = (sn > 0) ? ((size_t)sn < sizeof(suffix) ? (size_t)sn : sizeof(suffix) - 1) : 0;
    if (slen >= out_cap) {
        out[0] = '\0';
        return;
    }
    size_t plen = max_len > slen ? (max_len - slen) : 0;
    if (plen > full_len) {
        plen = full_len;
    }
    char prefix[LOCAL_MCP_LLM_TOOL_NAME_MAX + 1];
    memcpy(prefix, full, plen);
    prefix[plen] = '\0';
    memcpy(out, prefix, plen);
    memcpy(out + plen, suffix, slen);
    out[plen + slen] = '\0';
}

/* HTTP MCP session pool (preserves Mcp-Session-Id across calls) */
#define LOCAL_MCP_HTTP_POOL_MAX 16
#define LOCAL_MCP_HTTP_POOL_TTL 1800

typedef struct {
    bool             used;
    bool             in_use;
    char             key[768];
    int64_t          last_used;
    mf_mcp_client_t* client;
} http_pool_slot_t;

static pthread_mutex_t  s_http_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static http_pool_slot_t s_http_pool[LOCAL_MCP_HTTP_POOL_MAX];

static void
http_pool_key(const mf_mcp_server_t* srv, char* out, size_t cap)
{
    uint64_t    h = 1469598103934665603ULL;
    const char* p = srv->headers_json;
    while (p && *p) {
        h ^= (unsigned char)*p++;
        h *= 1099511628211ULL;
    }
    snprintf(out, cap, "%s|%s|%016llx", srv->name, srv->url, (unsigned long long)h);
}

void
coding_lmcp_pool_priv_http_shutdown(void)
{
    pthread_mutex_lock(&s_http_pool_lock);
    for (int i = 0; i < LOCAL_MCP_HTTP_POOL_MAX; i++) {
        if (s_http_pool[i].used && !s_http_pool[i].in_use) {
            mf_mcp_client_free(s_http_pool[i].client);
            memset(&s_http_pool[i], 0, sizeof(s_http_pool[i]));
        } else if (s_http_pool[i].used) {
            s_http_pool[i].key[0] = '\0'; /* mark stale for free on release */
        }
    }
    pthread_mutex_unlock(&s_http_pool_lock);
}

mf_mcp_client_t*
coding_lmcp_http_pool_acquire(const mf_mcp_server_t* srv, char* out_err, size_t err_cap)
{
    char key[768];
    http_pool_key(srv, key, sizeof(key));
    int64_t now = (int64_t)time(NULL);

    pthread_mutex_lock(&s_http_pool_lock);
    for (int i = 0; i < LOCAL_MCP_HTTP_POOL_MAX; i++) {
        if (!s_http_pool[i].used || s_http_pool[i].in_use) {
            continue;
        }
        if (now - s_http_pool[i].last_used > LOCAL_MCP_HTTP_POOL_TTL) {
            mf_mcp_client_free(s_http_pool[i].client);
            memset(&s_http_pool[i], 0, sizeof(s_http_pool[i]));
            continue;
        }
        if (strcmp(s_http_pool[i].key, key) == 0) {
            s_http_pool[i].in_use = true;
            s_http_pool[i].last_used = now;
            mf_mcp_client_t* c = s_http_pool[i].client;
            pthread_mutex_unlock(&s_http_pool_lock);
            coding_lmcp_attach_client_hooks(c, srv, NULL);
            return c;
        }
    }
    pthread_mutex_unlock(&s_http_pool_lock);

    mf_mcp_client_t* fresh = mf_mcp_client_new(srv);
    if (!fresh) {
        if (out_err && err_cap > 0) {
            snprintf(out_err, err_cap, "failed to allocate local MCP HTTP client");
        }
        return NULL;
    }
    coding_lmcp_attach_client_hooks(fresh, srv, NULL);
    if (mf_mcp_client_initialize(fresh, out_err, err_cap) != 0) {
        if (fresh->last_http_status == 401) {
            coding_lmcp_status_update(srv, false, "error", "oauth_required", 0, 0, out_err, 0);
        }
        mf_mcp_client_free(fresh);
        return NULL;
    }

    pthread_mutex_lock(&s_http_pool_lock);
    int     slot = -1;
    int     lru = -1;
    int64_t lru_ts = 0;
    for (int i = 0; i < LOCAL_MCP_HTTP_POOL_MAX; i++) {
        if (!s_http_pool[i].used) {
            slot = i;
            break;
        }
        if (!s_http_pool[i].in_use && (lru < 0 || s_http_pool[i].last_used < lru_ts)) {
            lru = i;
            lru_ts = s_http_pool[i].last_used;
        }
    }
    if (slot < 0 && lru >= 0) {
        mf_mcp_client_free(s_http_pool[lru].client);
        memset(&s_http_pool[lru], 0, sizeof(s_http_pool[lru]));
        slot = lru;
    }
    if (slot >= 0) {
        s_http_pool[slot].used = true;
        s_http_pool[slot].in_use = true;
        snprintf(s_http_pool[slot].key, sizeof(s_http_pool[slot].key), "%s", key);
        s_http_pool[slot].last_used = now;
        s_http_pool[slot].client = fresh;
    }
    pthread_mutex_unlock(&s_http_pool_lock);
    return fresh;
}

void
coding_lmcp_http_pool_release(mf_mcp_client_t* client, bool discard)
{
    if (!client) {
        return;
    }
    bool found = false;
    pthread_mutex_lock(&s_http_pool_lock);
    for (int i = 0; i < LOCAL_MCP_HTTP_POOL_MAX; i++) {
        if (s_http_pool[i].used && s_http_pool[i].client == client) {
            found = true;
            if (discard || s_http_pool[i].key[0] == '\0') {
                mf_mcp_client_free(client);
                memset(&s_http_pool[i], 0, sizeof(s_http_pool[i]));
            } else {
                s_http_pool[i].in_use = false;
                s_http_pool[i].last_used = (int64_t)time(NULL);
            }
            break;
        }
    }
    pthread_mutex_unlock(&s_http_pool_lock);
    if (!found) {
        mf_mcp_client_free(client);
    }
}
