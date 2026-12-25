#include "services/ai/coding/mcp/coding_local_mcp_pool_priv.h"
#include "services/ai/tools/mcp/mcp_stdio_pool.h"

#include <limits.h>
#include <pthread.h>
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

void
coding_local_mcp_invalidate_cache(void)
{
    pthread_mutex_lock(&s_cache_lock);
    coding_local_mcp_free_tools(s_cache.tools, s_cache.count);
    free(s_cache.entries);
    memset(&s_cache, 0, sizeof(s_cache));
    pthread_mutex_unlock(&s_cache_lock);
    (void)mf_mcp_stdio_pool_shutdown();
    coding_lmcp_pool_priv_http_shutdown();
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
        const char* auth_def = coding_lmcp_pool_priv_detect_auth_status(srv);
        if (!srv->enabled) {
            coding_lmcp_status_update(srv, lazy, "disabled", auth_def, 0, 0, "", 0);
            continue;
        }
        if (lazy) {
            coding_lmcp_status_update(srv, true, "idle", auth_def, 0, 0, "", 0);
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
        coding_lmcp_status_update(srv, false, "starting", auth_def, 0, 0, "", 0);
        if (use_stdio_pool) {
            int64_t sid = coding_lmcp_pool_server_id(srv);
            client = mf_mcp_stdio_pool_acquire(1, sid, srv, ierr, sizeof(ierr));
            if (!client) {
                coding_lmcp_status_update(srv, false, "error", auth_def, 0, 0, ierr, 0);
                continue;
            }
            coding_lmcp_attach_client_hooks(client, srv, workspace_root);
        } else if (use_http_pool) {
            client = coding_lmcp_http_pool_acquire(srv, ierr, sizeof(ierr));
            if (!client) {
                coding_lmcp_status_update(srv, false, "error", auth_def, 0, 0, ierr, 0);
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
                const char* auth_st =
                    (client->last_http_status == 401) ? "oauth_required" : auth_def;
                coding_lmcp_status_update(srv, false, "error", auth_st, 0, 0, ierr, 0);
                mf_mcp_client_free(client);
                continue;
            }
        }
        mf_mcp_server_tool_t* tools = NULL;
        size_t                tcnt = 0;
        if (mf_mcp_client_list_tools(client, srv->id, 1, &tools, &tcnt) != 0 || !tools) {
            coding_lmcp_status_update(
                srv, false, "error", auth_def, 0, 0, "tools/list failed", 0);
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
        coding_lmcp_status_update(srv, false, "ready", auth_def, tcnt, 0, "", dur_ms);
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
                    coding_lmcp_pool_priv_format_llm_name(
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
                        coding_lmcp_pool_priv_format_llm_name(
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
