#include "services/ai/coding/coding_local_mcp_priv.h"
#include "services/ai/tools/mcp/mcp_stdio_pool.h"

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    char llm_name[LOCAL_MCP_LLM_TOOL_NAME_MAX + 1];
    char server_name[128];
    char tool_name[128];
} local_mcp_tool_entry_t;

typedef struct {
    bool                    valid;
    char                    workspace_root[PATH_MAX];
    char                    fingerprint[512];
    csilk_ai_tool_t*        tools;
    local_mcp_tool_entry_t* entries;
    size_t                  count;
} local_mcp_cache_t;

static pthread_mutex_t   s_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static local_mcp_cache_t s_cache;
static atomic_bool       s_mcp_pool_enabled = true;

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

static csilk_ai_tool_t*
clone_tools_array(const csilk_ai_tool_t* src, size_t count)
{
    if (!src || count == 0) {
        return NULL;
    }
    csilk_ai_tool_t* dst = (csilk_ai_tool_t*)calloc(count, sizeof(csilk_ai_tool_t));
    if (!dst) {
        return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        dst[i].type = "function";
        dst[i].function.name = strdup(src[i].function.name ? src[i].function.name : "");
        dst[i].function.description =
            strdup(src[i].function.description ? src[i].function.description : "");
        if (src[i].function.parameters_json) {
            size_t sl = 0;
            char*  ss = csilk_json_serialize((csilk_json_t*)src[i].function.parameters_json, &sl);
            if (ss) {
                dst[i].function.parameters_json = csilk_json_parse(ss);
                free(ss);
            }
        }
        if (!dst[i].function.parameters_json) {
            dst[i].function.parameters_json = csilk_json_object();
        }
    }
    return dst;
}

void
coding_local_mcp_free_tools(csilk_ai_tool_t* tools, size_t count)
{
    if (!tools) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free((void*)tools[i].function.name);
        free((void*)tools[i].function.description);
        if (tools[i].function.parameters_json) {
            csilk_json_free((csilk_json_t*)tools[i].function.parameters_json);
        }
    }
    free(tools);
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

static void
local_mcp_format_llm_name(const char* server_name,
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
    uint64_t h = 1469598103934665603ULL;
    const char* p = srv->headers_json;
    while (p && *p) {
        h ^= (unsigned char)*p++;
        h *= 1099511628211ULL;
    }
    snprintf(out, cap, "%s|%s|%016llx", srv->name, srv->url, (unsigned long long)h);
}

static void
http_pool_shutdown(void)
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
    if (mf_mcp_client_initialize(fresh, out_err, err_cap) != 0) {
        mf_mcp_client_free(fresh);
        return NULL;
    }

    pthread_mutex_lock(&s_http_pool_lock);
    int slot = -1;
    int lru = -1;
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

void
coding_local_mcp_invalidate_cache(void)
{
    pthread_mutex_lock(&s_cache_lock);
    coding_local_mcp_free_tools(s_cache.tools, s_cache.count);
    free(s_cache.entries);
    memset(&s_cache, 0, sizeof(s_cache));
    pthread_mutex_unlock(&s_cache_lock);
    (void)mf_mcp_stdio_pool_shutdown();
    http_pool_shutdown();
}

size_t
coding_local_mcp_list_server_tools(const char* workspace_root,
                                   const char* server_name,
                                   char        out_names[][128],
                                   size_t      max_items)
{
    if (!server_name || !server_name[0] || !out_names || max_items == 0) {
        return 0;
    }
    size_t           tcnt = 0;
    csilk_ai_tool_t* tools = coding_local_mcp_build_tools(workspace_root, &tcnt);
    coding_local_mcp_free_tools(tools, tcnt);

    const char* ws_key = workspace_root ? workspace_root : "";
    size_t      matched = 0;
    pthread_mutex_lock(&s_cache_lock);
    if (s_cache.valid && s_cache.entries && strcmp(s_cache.workspace_root, ws_key) == 0) {
        for (size_t i = 0; i < s_cache.count && matched < max_items; i++) {
            if (strcmp(s_cache.entries[i].server_name, server_name) == 0 &&
                s_cache.entries[i].tool_name[0]) {
                snprintf(out_names[matched++], 128, "%s", s_cache.entries[i].tool_name);
            }
        }
    }
    pthread_mutex_unlock(&s_cache_lock);
    return matched;
}

csilk_ai_tool_t*
coding_local_mcp_build_tools(const char* workspace_root, size_t* out_count)
{
    if (out_count) {
        *out_count = 0;
    }
    coding_lmcp_cfg_t cfg;
    coding_lmcp_load_all_servers(workspace_root, &cfg);
    if (cfg.count == 0) {
        return NULL;
    }

    const char* ws_key = workspace_root ? workspace_root : "";
    pthread_mutex_lock(&s_cache_lock);
    if (s_cache.valid && strcmp(s_cache.workspace_root, ws_key) == 0 &&
        strcmp(s_cache.fingerprint, cfg.fingerprint) == 0) {
        csilk_ai_tool_t* cloned = clone_tools_array(s_cache.tools, s_cache.count);
        if (out_count) {
            *out_count = cloned ? s_cache.count : 0;
        }
        pthread_mutex_unlock(&s_cache_lock);
        return cloned;
    }
    pthread_mutex_unlock(&s_cache_lock);

    csilk_ai_tool_t*        built = NULL;
    local_mcp_tool_entry_t* entries = NULL;
    size_t                  total = 0;

    for (size_t i = 0; i < cfg.count; i++) {
        const mf_mcp_server_t* srv = &cfg.servers[i];
        if (!srv->enabled) {
            continue;
        }
        bool             use_pool =
            (srv->transport == MCP_TRANSPORT_STDIO && coding_local_mcp_is_pool_enabled());
        mf_mcp_client_t* client = NULL;
        char             ierr[256] = {0};
        if (use_pool) {
            int64_t sid = coding_lmcp_pool_server_id(srv);
            client = mf_mcp_stdio_pool_acquire(1, sid, srv, ierr, sizeof(ierr));
            if (!client) {
                continue;
            }
        } else {
            client = mf_mcp_client_new(srv);
            if (!client) {
                continue;
            }
            if (mf_mcp_client_initialize(client, ierr, sizeof(ierr)) != 0) {
                mf_mcp_client_free(client);
                continue;
            }
        }
        mf_mcp_server_tool_t* tools = NULL;
        size_t                tcnt = 0;
        if (mf_mcp_client_list_tools(client, srv->id, 1, &tools, &tcnt) != 0 || !tools) {
            if (use_pool) {
                mf_mcp_stdio_pool_discard(client);
            } else {
                mf_mcp_client_free(client);
            }
            continue;
        }
        csilk_ai_tool_t* nb =
            (csilk_ai_tool_t*)realloc(built, (total + tcnt) * sizeof(csilk_ai_tool_t));
        if (nb) {
            built = nb;
            local_mcp_tool_entry_t* ne = (local_mcp_tool_entry_t*)realloc(
                entries, (total + tcnt) * sizeof(local_mcp_tool_entry_t));
            if (ne) {
                entries = ne;
                for (size_t j = 0; j < tcnt; j++) {
                    if (!coding_lmcp_tool_is_allowed(&cfg.filters[i], tools[j].tool_name)) {
                        continue;
                    }
                    char llm_name[LOCAL_MCP_LLM_TOOL_NAME_MAX + 1];
                    local_mcp_format_llm_name(
                        srv->name, tools[j].tool_name, false, 0, llm_name, sizeof(llm_name));
                    for (unsigned seq = 0; seq < 1024; seq++) {
                        bool dup = false;
                        for (size_t k = 0; k < total; k++) {
                            if (strcmp(entries[k].llm_name, llm_name) == 0) {
                                dup = true;
                                break;
                            }
                        }
                        if (!dup) {
                            break;
                        }
                        local_mcp_format_llm_name(
                            srv->name, tools[j].tool_name, true, seq, llm_name, sizeof(llm_name));
                    }
                    csilk_json_t* schema = tools[j].input_schema[0]
                                               ? csilk_json_parse(tools[j].input_schema)
                                               : NULL;
                    if (!schema) {
                        schema = csilk_json_object();
                    }
                    snprintf(entries[total].llm_name, sizeof(entries[total].llm_name), "%s", llm_name);
                    snprintf(entries[total].server_name,
                             sizeof(entries[total].server_name),
                             "%s",
                             srv->name);
                    snprintf(entries[total].tool_name,
                             sizeof(entries[total].tool_name),
                             "%s",
                             tools[j].tool_name);
                    built[total++] = (csilk_ai_tool_t){
                        .type = "function",
                        .function =
                            {
                                .name = strdup(llm_name),
                                .description = strdup(tools[j].description[0]
                                                          ? tools[j].description
                                                          : "(local MCP tool)"),
                                .parameters_json = schema,
                            },
                    };
                }
            }
        }
        free(tools);
        if (use_pool) {
            mf_mcp_stdio_pool_release(client);
        } else {
            mf_mcp_client_free(client);
        }
    }

    pthread_mutex_lock(&s_cache_lock);
    coding_local_mcp_free_tools(s_cache.tools, s_cache.count);
    free(s_cache.entries);
    s_cache.tools = built;
    s_cache.entries = entries;
    s_cache.count = total;
    s_cache.valid = true;
    snprintf(s_cache.workspace_root, sizeof(s_cache.workspace_root), "%s", ws_key);
    snprintf(s_cache.fingerprint, sizeof(s_cache.fingerprint), "%s", cfg.fingerprint);
    csilk_ai_tool_t* out = clone_tools_array(s_cache.tools, s_cache.count);
    if (out_count) {
        *out_count = out ? s_cache.count : 0;
    }
    pthread_mutex_unlock(&s_cache_lock);
    return out;
}


bool
coding_lmcp_cache_resolve_name(const char* workspace_root,
                               const char* fingerprint_or_null,
                               const char* qualified_name,
                               char*       out_server,
                               size_t      server_cap,
                               char*       out_tool,
                               size_t      tool_cap,
                               bool*       out_cache_fresh)
{
    if (out_cache_fresh) {
        *out_cache_fresh = false;
    }
    if (!qualified_name || !out_server || server_cap == 0 || !out_tool || tool_cap == 0) {
        return false;
    }
    const char* ws_key = workspace_root ? workspace_root : "";
    bool        resolved = false;

    pthread_mutex_lock(&s_cache_lock);
    bool fp_ok = (!fingerprint_or_null || strcmp(s_cache.fingerprint, fingerprint_or_null) == 0);
    if (s_cache.valid && s_cache.entries && strcmp(s_cache.workspace_root, ws_key) == 0 && fp_ok) {
        if (out_cache_fresh) {
            *out_cache_fresh = true;
        }
        for (size_t i = 0; i < s_cache.count; i++) {
            if (strcmp(s_cache.entries[i].llm_name, qualified_name) == 0) {
                snprintf(out_server, server_cap, "%s", s_cache.entries[i].server_name);
                snprintf(out_tool, tool_cap, "%s", s_cache.entries[i].tool_name);
                resolved = true;
                break;
            }
        }
    }
    pthread_mutex_unlock(&s_cache_lock);
    return resolved;
}
