#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/mcp/coding_local_mcp_priv.h"
#include "services/ai/tools/mcp/mcp_stdio_pool.h"

#include <limits.h>
#include <openssl/crypto.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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

static pthread_mutex_t          s_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static local_mcp_cache_t        s_cache;
static atomic_bool              s_mcp_pool_enabled = true;
static atomic_bool              s_mcp_lazy_startup = false;
static pthread_mutex_t          s_status_lock = PTHREAD_MUTEX_INITIALIZER;
static coding_local_mcp_status_t s_statuses[LOCAL_MCP_MAX_SERVERS];
static size_t                   s_status_count = 0;
static pthread_mutex_t          s_elicit_lock = PTHREAD_MUTEX_INITIALIZER;
static coding_mcp_elicitation_cb_t s_elicit_cb = NULL;
static void*                    s_elicit_udata = NULL;
static char                     s_elicit_ws[PATH_MAX];

void
coding_local_mcp_set_lazy_startup(bool enabled)
{
    atomic_store(&s_mcp_lazy_startup, enabled);
}

bool
coding_local_mcp_is_lazy_startup(void)
{
    return atomic_load(&s_mcp_lazy_startup);
}

void
coding_local_mcp_set_elicitation_handler(coding_mcp_elicitation_cb_t cb, void* user_data)
{
    pthread_mutex_lock(&s_elicit_lock);
    s_elicit_cb = cb;
    s_elicit_udata = user_data;
    pthread_mutex_unlock(&s_elicit_lock);
}

int
coding_lmcp_elicitation_bridge(const char* server_name,
                               const char* params_json,
                               char*       out_response_json,
                               size_t      out_cap,
                               void*       user_data)
{
    (void)user_data;
    if (!out_response_json || out_cap == 0) {
        return -1;
    }
    out_response_json[0] = '\0';

    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&s_elicit_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", s_elicit_ws);
    coding_mcp_elicitation_cb_t cb = s_elicit_cb;
    void*                       ud = s_elicit_udata;
    pthread_mutex_unlock(&s_elicit_lock);

    csilk_json_t* p = (params_json && params_json[0]) ? csilk_json_parse(params_json) : NULL;
    const char*   msg = p ? csilk_json_get_string(p, "message") : NULL;
    const csilk_json_t* sch = p ? csilk_json_get(p, "requestedSchema") : NULL;
    char*         sch_str = sch ? csilk_json_serialize(sch, NULL) : NULL;

    char* hook_content = NULL;
    coding_hook_elicit_action_t hact = coding_hooks_run_elicitation(
        ws_copy, server_name, msg ? msg : "", sch_str, &hook_content);
    free(sch_str);
    csilk_json_free(p);

    if (hact == CODING_HOOK_ELICIT_ACCEPT) {
        csilk_json_t* r = csilk_json_object();
        csilk_json_add_string(r, "action", "accept");
        if (hook_content && hook_content[0]) {
            csilk_json_t* cobj = csilk_json_parse(hook_content);
            if (cobj) {
                csilk_json_add_object(r, "content", cobj);
            }
        }
        char* s = csilk_json_serialize(r, NULL);
        csilk_json_free(r);
        free(hook_content);
        if (s) {
            snprintf(out_response_json, out_cap, "%s", s);
            free(s);
            return 0;
        }
        return -1;
    }
    free(hook_content);
    if (hact == CODING_HOOK_ELICIT_DECLINE) {
        snprintf(out_response_json, out_cap, "{\"action\":\"decline\"}");
        return 0;
    }
    if (hact == CODING_HOOK_ELICIT_CANCEL) {
        snprintf(out_response_json, out_cap, "{\"action\":\"cancel\"}");
        return 0;
    }
    if (cb) {
        return cb(server_name, params_json, out_response_json, out_cap, ud);
    }
    snprintf(out_response_json, out_cap, "{\"action\":\"decline\"}");
    return 0;
}

void
coding_lmcp_attach_client_hooks(mf_mcp_client_t*       client,
                                const mf_mcp_server_t* srv,
                                const char*            workspace_root)
{
    if (!client) {
        return;
    }
    if (workspace_root && workspace_root[0]) {
        pthread_mutex_lock(&s_elicit_lock);
        snprintf(s_elicit_ws, sizeof(s_elicit_ws), "%s", workspace_root);
        pthread_mutex_unlock(&s_elicit_lock);
    }
    mf_mcp_client_set_elicitation_handler(client, coding_lmcp_elicitation_bridge, NULL);
    if (srv && srv->transport == MCP_TRANSPORT_HTTP) {
        bool has_auth = (srv->secret_ref[0] != '\0') ||
                        (srv->headers_json[0] &&
                         strcasestr(srv->headers_json, "\"authorization\"") != NULL);
        if (!has_auth) {
            char tok[1024] = {0};
            if (coding_local_mcp_oauth_get_bearer(srv->name, tok, sizeof(tok)) == 0 && tok[0]) {
                mf_mcp_client_set_oauth_bearer(client, tok);
            }
            OPENSSL_cleanse(tok, sizeof(tok));
        }
    }
}

void
coding_lmcp_status_update(const mf_mcp_server_t* srv,
                          bool                   lazy,
                          const char*            startup_state,
                          const char*            auth_status,
                          size_t                 tool_count,
                          size_t                 resource_count,
                          const char*            last_error,
                          long                   duration_ms)
{
    if (!srv || !srv->name[0]) {
        return;
    }
    pthread_mutex_lock(&s_status_lock);
    size_t idx = SIZE_MAX;
    for (size_t i = 0; i < s_status_count; i++) {
        if (strcmp(s_statuses[i].name, srv->name) == 0) {
            idx = i;
            break;
        }
    }
    if (idx == SIZE_MAX && s_status_count < LOCAL_MCP_MAX_SERVERS) {
        idx = s_status_count++;
        memset(&s_statuses[idx], 0, sizeof(s_statuses[idx]));
        snprintf(s_statuses[idx].name, sizeof(s_statuses[idx].name), "%s", srv->name);
    }
    if (idx != SIZE_MAX) {
        coding_local_mcp_status_t* st = &s_statuses[idx];
        snprintf(st->transport,
                 sizeof(st->transport),
                 "%s",
                 srv->transport == MCP_TRANSPORT_HTTP ? "http" : "stdio");
        st->enabled = srv->enabled;
        st->lazy_startup = lazy;
        if (startup_state) {
            snprintf(st->startup_state, sizeof(st->startup_state), "%s", startup_state);
        }
        if (auth_status) {
            snprintf(st->auth_status, sizeof(st->auth_status), "%s", auth_status);
        }
        st->tool_count = tool_count;
        st->resource_count = resource_count;
        snprintf(st->last_error, sizeof(st->last_error), "%s", last_error ? last_error : "");
        st->last_duration_ms = duration_ms;
    }
    pthread_mutex_unlock(&s_status_lock);
}

static const char*
detect_auth_status(const mf_mcp_server_t* srv)
{
    if (!srv || srv->transport != MCP_TRANSPORT_HTTP) {
        return "unsupported";
    }
    if (srv->headers_json[0] && strcasestr(srv->headers_json, "\"authorization\"") != NULL) {
        return "bearer_token";
    }
    if (coding_local_mcp_oauth_has_token(srv->name)) {
        return "oauth";
    }
    return "not_logged_in";
}

size_t
coding_local_mcp_get_status_list(const char*                workspace_root,
                                 coding_local_mcp_status_t* out,
                                 size_t                     max_items)
{
    if (!out || max_items == 0) {
        return 0;
    }
    coding_lmcp_cfg_t cfg;
    coding_lmcp_load_all_servers(workspace_root, &cfg);
    size_t n = 0;
    pthread_mutex_lock(&s_status_lock);
    for (size_t i = 0; i < cfg.count && n < max_items; i++) {
        const mf_mcp_server_t* srv = &cfg.servers[i];
        bool lazy = cfg.extras[i].lazy_startup || coding_local_mcp_is_lazy_startup();
        coding_local_mcp_status_t* found = NULL;
        for (size_t j = 0; j < s_status_count; j++) {
            if (strcmp(s_statuses[j].name, srv->name) == 0) {
                found = &s_statuses[j];
                break;
            }
        }
        if (found) {
            out[n] = *found;
            out[n].enabled = srv->enabled;
            out[n].lazy_startup = lazy;
            if (strcmp(out[n].auth_status, "oauth_required") != 0) {
                snprintf(out[n].auth_status, sizeof(out[n].auth_status), "%s", detect_auth_status(srv));
            }
        } else {
            memset(&out[n], 0, sizeof(out[n]));
            snprintf(out[n].name, sizeof(out[n].name), "%s", srv->name);
            snprintf(out[n].transport,
                     sizeof(out[n].transport),
                     "%s",
                     srv->transport == MCP_TRANSPORT_HTTP ? "http" : "stdio");
            out[n].enabled = srv->enabled;
            out[n].lazy_startup = lazy;
            snprintf(out[n].startup_state,
                     sizeof(out[n].startup_state),
                     "%s",
                     srv->enabled ? "idle" : "disabled");
            snprintf(out[n].auth_status, sizeof(out[n].auth_status), "%s", detect_auth_status(srv));
        }
        n++;
    }
    pthread_mutex_unlock(&s_status_lock);
    return n;
}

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
        bool lazy = cfg.extras[i].lazy_startup || coding_local_mcp_is_lazy_startup();
        if (!srv->enabled) {
            coding_lmcp_status_update(srv, lazy, "disabled", detect_auth_status(srv), 0, 0, "", 0);
            continue;
        }
        if (lazy) {
            coding_lmcp_status_update(srv, true, "idle", detect_auth_status(srv), 0, 0, "", 0);
            continue;
        }
        bool use_stdio_pool =
            (srv->transport == MCP_TRANSPORT_STDIO && coding_local_mcp_is_pool_enabled());
        bool use_http_pool =
            (srv->transport == MCP_TRANSPORT_HTTP && coding_local_mcp_is_pool_enabled());
        mf_mcp_client_t* client = NULL;
        char             ierr[256] = {0};
        struct timespec  t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        coding_lmcp_status_update(srv, false, "starting", detect_auth_status(srv), 0, 0, "", 0);
        if (use_stdio_pool) {
            int64_t sid = coding_lmcp_pool_server_id(srv);
            client = mf_mcp_stdio_pool_acquire(1, sid, srv, ierr, sizeof(ierr));
            if (!client) {
                coding_lmcp_status_update(srv, false, "error", detect_auth_status(srv), 0, 0, ierr, 0);
                continue;
            }
            coding_lmcp_attach_client_hooks(client, srv, workspace_root);
        } else if (use_http_pool) {
            client = coding_lmcp_http_pool_acquire(srv, ierr, sizeof(ierr));
            if (!client) {
                coding_lmcp_status_update(srv, false, "error", detect_auth_status(srv), 0, 0, ierr, 0);
                continue;
            }
            coding_lmcp_attach_client_hooks(client, srv, workspace_root);
        } else {
            client = mf_mcp_client_new(srv);
            if (!client) {
                continue;
            }
            coding_lmcp_attach_client_hooks(client, srv, workspace_root);
            if (mf_mcp_client_initialize(client, ierr, sizeof(ierr)) != 0) {
                const char* auth_st = (client->last_http_status == 401)
                                          ? "oauth_required"
                                          : detect_auth_status(srv);
                coding_lmcp_status_update(srv, false, "error", auth_st, 0, 0, ierr, 0);
                mf_mcp_client_free(client);
                continue;
            }
        }
        mf_mcp_server_tool_t* tools = NULL;
        size_t                tcnt = 0;
        if (mf_mcp_client_list_tools(client, srv->id, 1, &tools, &tcnt) != 0 || !tools) {
            coding_lmcp_status_update(srv, false, "error", detect_auth_status(srv), 0, 0, "tools/list failed", 0);
            if (use_stdio_pool) {
                mf_mcp_stdio_pool_discard(client);
            } else if (use_http_pool) {
                coding_lmcp_http_pool_release(client, true);
            } else {
                mf_mcp_client_free(client);
            }
            continue;
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        long dur_ms = (long)((t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L);
        coding_lmcp_status_update(srv, false, "ready", detect_auth_status(srv), tcnt, 0, "", dur_ms);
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
        if (use_stdio_pool) {
            mf_mcp_stdio_pool_release(client);
        } else if (use_http_pool) {
            coding_lmcp_http_pool_release(client, false);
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
