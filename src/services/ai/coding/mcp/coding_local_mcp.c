#include "services/ai/coding/mcp/coding_local_mcp_priv.h"
#include "services/ai/tools/mcp/mcp_stdio_pool.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int
coding_local_mcp_test_server(const char* workspace_root,
                             const char* name,
                             size_t*     out_tool_count,
                             char*       err_buf,
                             size_t      err_cap)
{
    if (out_tool_count) {
        *out_tool_count = 0;
    }
    coding_lmcp_cfg_t cfg;
    coding_lmcp_load_all_servers(workspace_root, &cfg);
    const mf_mcp_server_t* srv = coding_lmcp_find_server_by_name(&cfg, name);
    if (!srv) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "MCP server '%s' not found", name ? name : "");
        }
        return -1;
    }
    mf_mcp_client_t* client = mf_mcp_client_new(srv);
    if (!client) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to allocate MCP client");
        }
        return -1;
    }
    char ierr[512] = {0};
    if (mf_mcp_client_initialize(client, ierr, sizeof(ierr)) != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "%s", ierr[0] ? ierr : "MCP initialize failed");
        }
        mf_mcp_client_free(client);
        return -1;
    }
    mf_mcp_server_tool_t* tools = NULL;
    size_t                tcnt = 0;
    if (mf_mcp_client_list_tools(client, srv->id, 1, &tools, &tcnt) != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf,
                     err_cap,
                     "%s",
                     client->last_error[0] ? client->last_error : "MCP tools/list failed");
        }
        mf_mcp_client_free(client);
        return -1;
    }
    size_t filtered_cnt = 0;
    size_t srv_idx = (size_t)(srv - cfg.servers);
    for (size_t j = 0; j < tcnt; j++) {
        if (coding_lmcp_tool_is_allowed(&cfg.filters[srv_idx], tools[j].tool_name)) {
            filtered_cnt++;
        }
    }
    free(tools);
    mf_mcp_client_free(client);
    if (out_tool_count) {
        *out_tool_count = filtered_cnt;
    }
    return 0;
}

char*
coding_local_mcp_dispatch_cancel(const char*          workspace_root,
                                 const char*          qualified_name,
                                 const csilk_json_t*  args,
                                 const volatile bool* cancel_token)
{
    if (!qualified_name) {
        return strdup("{\"error\":\"malformed local MCP tool name\"}");
    }
    bool is_new_fmt = (strncmp(qualified_name, "mcp_local__", 11) == 0);
    bool is_legacy_fmt = (strncmp(qualified_name, "mcp_local:", 10) == 0);
    if (!is_new_fmt && !is_legacy_fmt) {
        return strdup("{\"error\":\"malformed local MCP tool name\"}");
    }

    coding_lmcp_cfg_t cfg;
    coding_lmcp_load_all_servers(workspace_root, &cfg);

    char server_name[128] = {0};
    char tool_name[128] = {0};

    if (is_legacy_fmt) {
        const char* rest = qualified_name + 10;
        const char* sep = strchr(rest, ':');
        if (!sep || sep == rest || !sep[1]) {
            return strdup(
                "{\"error\":\"malformed local MCP tool name (expected mcp_local:<server>:<tool>)\"}");
        }
        size_t slen = (size_t)(sep - rest);
        if (slen >= sizeof(server_name)) {
            return strdup("{\"error\":\"local MCP server name too long\"}");
        }
        memcpy(server_name, rest, slen);
        server_name[slen] = '\0';
        snprintf(tool_name, sizeof(tool_name), "%s", sep + 1);
    } else {
        bool cache_fresh = false;
        bool resolved = coding_lmcp_cache_resolve_name(workspace_root,
                                                       cfg.fingerprint,
                                                       qualified_name,
                                                       server_name,
                                                       sizeof(server_name),
                                                       tool_name,
                                                       sizeof(tool_name),
                                                       &cache_fresh);

        const char* rest = qualified_name + 11;
        size_t      best_srv_idx = SIZE_MAX;
        size_t      best_slen = 0;
        const char* candidate_tool = NULL;
        if (!resolved) {
            for (size_t i = 0; i < cfg.count; i++) {
                char s_san[128];
                coding_lmcp_sanitize_segment(cfg.servers[i].name, s_san, sizeof(s_san), "server");
                size_t slen = strlen(s_san);
                if (slen > best_slen && strncmp(rest, s_san, slen) == 0 && rest[slen] == '_' &&
                    rest[slen + 1] == '_' && rest[slen + 2] != '\0') {
                    best_slen = slen;
                    best_srv_idx = i;
                    candidate_tool = rest + slen + 2;
                }
            }
        }

        if (!resolved && !cache_fresh &&
            (best_srv_idx == SIZE_MAX || strlen(qualified_name) == LOCAL_MCP_LLM_TOOL_NAME_MAX)) {
            size_t           tmp_cnt = 0;
            csilk_ai_tool_t* tmp_tools = coding_local_mcp_build_tools(workspace_root, &tmp_cnt);
            coding_local_mcp_free_tools(tmp_tools, tmp_cnt);

            resolved = coding_lmcp_cache_resolve_name(workspace_root,
                                                      NULL,
                                                      qualified_name,
                                                      server_name,
                                                      sizeof(server_name),
                                                      tool_name,
                                                      sizeof(tool_name),
                                                      NULL);
        }

        if (!resolved) {
            if (best_srv_idx != SIZE_MAX && candidate_tool) {
                snprintf(server_name, sizeof(server_name), "%s", cfg.servers[best_srv_idx].name);
                snprintf(tool_name, sizeof(tool_name), "%s", candidate_tool);
            } else {
                const char* sep = strstr(rest, "__");
                if (!sep || sep == rest || !sep[2]) {
                    return strdup(
                        "{\"error\":\"malformed local MCP tool name (expected mcp_local__<server>__<tool>)\"}");
                }
                size_t slen = (size_t)(sep - rest);
                if (slen >= sizeof(server_name)) {
                    return strdup("{\"error\":\"local MCP server name too long\"}");
                }
                memcpy(server_name, rest, slen);
                server_name[slen] = '\0';
                snprintf(tool_name, sizeof(tool_name), "%s", sep + 2);
            }
        }
    }

    const mf_mcp_server_t* srv = coding_lmcp_find_server_by_name(&cfg, server_name);
    if (!srv || !srv->enabled) {
        return strdup("{\"error\":\"local MCP server not found or disabled\"}");
    }
    size_t srv_idx = (size_t)(srv - cfg.servers);
    if (!coding_lmcp_tool_is_allowed(&cfg.filters[srv_idx], tool_name)) {
        return strdup("{\"error\":\"local MCP tool disabled by server policy\"}");
    }

    char* args_json = args ? csilk_json_serialize(args, NULL) : strdup("{}");
    char  err_buf[512] = {0};
    char* res = NULL;
    bool  use_pool =
        (srv->transport == MCP_TRANSPORT_STDIO && coding_local_mcp_is_pool_enabled());

    if (use_pool) {
        int64_t sid = coding_lmcp_pool_server_id(srv);
        for (int attempt = 0; attempt < 2 && !res; attempt++) {
            err_buf[0] = '\0';
            mf_mcp_client_t* client = mf_mcp_stdio_pool_acquire(1, sid, srv, err_buf, sizeof(err_buf));
            if (!client) {
                break;
            }
            coding_lmcp_attach_client_hooks(client, srv, workspace_root);
            mf_mcp_client_set_cancel_token(client, cancel_token);
            res = mf_mcp_client_call_tool(
                client, tool_name, args_json ? args_json : "{}", err_buf, sizeof(err_buf));
            mf_mcp_client_set_cancel_token(client, NULL);
            if (res) {
                coding_lmcp_status_update(srv, cfg.extras[srv_idx].lazy_startup, "ready", "unsupported", 0, 0, "", 0);
                mf_mcp_stdio_pool_release(client);
            } else {
                mf_mcp_stdio_pool_discard(client);
            }
        }
        free(args_json);
    } else if (srv->transport == MCP_TRANSPORT_HTTP && coding_local_mcp_is_pool_enabled()) {
        for (int attempt = 0; attempt < 2 && !res; attempt++) {
            err_buf[0] = '\0';
            mf_mcp_client_t* client = coding_lmcp_http_pool_acquire(srv, err_buf, sizeof(err_buf));
            if (!client) {
                break;
            }
            coding_lmcp_attach_client_hooks(client, srv, workspace_root);
            mf_mcp_client_set_cancel_token(client, cancel_token);
            res = mf_mcp_client_call_tool(
                client, tool_name, args_json ? args_json : "{}", err_buf, sizeof(err_buf));
            mf_mcp_client_set_cancel_token(client, NULL);
            if (res) {
                coding_lmcp_status_update(srv, cfg.extras[srv_idx].lazy_startup, "ready",
                                          coding_local_mcp_oauth_has_token(srv->name) ? "oauth" : NULL, 0, 0, "", 0);
            } else if (client->last_http_status == 401) {
                coding_lmcp_status_update(srv, cfg.extras[srv_idx].lazy_startup, "error", "oauth_required", 0, 0, err_buf, 0);
            }
            coding_lmcp_http_pool_release(client, res == NULL);
        }
        free(args_json);
    } else {
        mf_mcp_client_t* client = mf_mcp_client_new(srv);
        if (!client) {
            free(args_json);
            return strdup("{\"error\":\"failed to allocate local MCP client\"}");
        }
        mf_mcp_client_set_cancel_token(client, cancel_token);
        if (mf_mcp_client_initialize(client, err_buf, sizeof(err_buf)) != 0) {
            csilk_json_t* eo = csilk_json_object();
            csilk_json_add_string(eo, "error", err_buf[0] ? err_buf : "MCP initialize failed");
            char* out = csilk_json_serialize(eo, NULL);
            csilk_json_free(eo);
            mf_mcp_client_free(client);
            free(args_json);
            return out ? out : strdup("{\"error\":\"MCP initialize failed\"}");
        }
        res = mf_mcp_client_call_tool(
            client, tool_name, args_json ? args_json : "{}", err_buf, sizeof(err_buf));
        mf_mcp_client_set_cancel_token(client, NULL);
        free(args_json);
        mf_mcp_client_free(client);
    }
    if (!res) {
        csilk_json_t* eo = csilk_json_object();
        csilk_json_add_string(eo, "error", err_buf[0] ? err_buf : "MCP tool call failed");
        char* out = csilk_json_serialize(eo, NULL);
        csilk_json_free(eo);
        return out ? out : strdup("{\"error\":\"MCP tool call failed\"}");
    }
    return res;
}

char*
coding_local_mcp_dispatch(const char*         workspace_root,
                          const char*         qualified_name,
                          const csilk_json_t* args)
{
    return coding_local_mcp_dispatch_cancel(workspace_root, qualified_name, args, NULL);
}

char*
coding_local_mcp_call_server_tool(const char*          workspace_root,
                                  const char*          server_name,
                                  const char*          tool_name,
                                  const csilk_json_t*  args,
                                  const volatile bool* cancel_token,
                                  bool*                out_is_error,
                                  char*                err_buf,
                                  size_t               err_cap)
{
    if (out_is_error) {
        *out_is_error = false;
    }
    if (!server_name || !server_name[0] || !tool_name || !tool_name[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "server and tool are required");
        }
        return NULL;
    }
    coding_lmcp_cfg_t cfg;
    coding_lmcp_load_all_servers(workspace_root, &cfg);
    const mf_mcp_server_t* srv = coding_lmcp_find_server_by_name(&cfg, server_name);
    if (!srv || !srv->enabled) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "MCP server '%s' not found or disabled", server_name);
        }
        return NULL;
    }
    size_t srv_idx = (size_t)(srv - cfg.servers);
    if (!coding_lmcp_tool_is_allowed(&cfg.filters[srv_idx], tool_name)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "MCP tool '%s' disabled by server policy", tool_name);
        }
        return NULL;
    }
    char* args_json = args ? csilk_json_serialize(args, NULL) : strdup("{}");
    char* res = NULL;
    char  lerr[512] = {0};
    bool  use_stdio_pool =
        (srv->transport == MCP_TRANSPORT_STDIO && coding_local_mcp_is_pool_enabled());
    bool  use_http_pool =
        (srv->transport == MCP_TRANSPORT_HTTP && coding_local_mcp_is_pool_enabled());
    if (use_stdio_pool) {
        int64_t sid = coding_lmcp_pool_server_id(srv);
        mf_mcp_client_t* client = mf_mcp_stdio_pool_acquire(1, sid, srv, lerr, sizeof(lerr));
        if (client) {
            coding_lmcp_attach_client_hooks(client, srv, workspace_root);
            mf_mcp_client_set_cancel_token(client, cancel_token);
            res = mf_mcp_client_call_tool(client, tool_name, args_json ? args_json : "{}", lerr, sizeof(lerr));
            mf_mcp_client_set_cancel_token(client, NULL);
            if (res) {
                coding_lmcp_status_update(srv, cfg.extras[srv_idx].lazy_startup, "ready", "unsupported", 0, 0, "", 0);
                mf_mcp_stdio_pool_release(client);
            } else {
                mf_mcp_stdio_pool_discard(client);
            }
        }
    } else if (use_http_pool) {
        mf_mcp_client_t* client = coding_lmcp_http_pool_acquire(srv, lerr, sizeof(lerr));
        if (client) {
            coding_lmcp_attach_client_hooks(client, srv, workspace_root);
            mf_mcp_client_set_cancel_token(client, cancel_token);
            res = mf_mcp_client_call_tool(client, tool_name, args_json ? args_json : "{}", lerr, sizeof(lerr));
            mf_mcp_client_set_cancel_token(client, NULL);
            if (res) {
                coding_lmcp_status_update(srv, cfg.extras[srv_idx].lazy_startup, "ready", NULL, 0, 0, "", 0);
            } else if (client->last_http_status == 401) {
                coding_lmcp_status_update(srv, cfg.extras[srv_idx].lazy_startup, "error", "oauth_required", 0, 0, lerr, 0);
            }
            coding_lmcp_http_pool_release(client, res == NULL);
        }
    } else {
        mf_mcp_client_t* client = mf_mcp_client_new(srv);
        if (client) {
            coding_lmcp_attach_client_hooks(client, srv, workspace_root);
            if (mf_mcp_client_initialize(client, lerr, sizeof(lerr)) == 0) {
                mf_mcp_client_set_cancel_token(client, cancel_token);
                res = mf_mcp_client_call_tool(client, tool_name, args_json ? args_json : "{}", lerr, sizeof(lerr));
                mf_mcp_client_set_cancel_token(client, NULL);
                if (res) {
                    coding_lmcp_status_update(srv, cfg.extras[srv_idx].lazy_startup, "ready", NULL, 0, 0, "", 0);
                }
            }
            mf_mcp_client_free(client);
        }
    }
    free(args_json);
    if (!res) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "%s", lerr[0] ? lerr : "MCP tool call failed");
        }
        if (out_is_error) {
            *out_is_error = true;
        }
        return NULL;
    }
    if (out_is_error) {
        csilk_json_t* pj = csilk_json_parse(res);
        if (pj && csilk_json_is_object(pj)) {
            *out_is_error = csilk_json_as_bool(csilk_json_get(pj, "isError"), false);
        }
        csilk_json_free(pj);
    }
    return res;
}

static char*
call_mcp_server_fn_ex(const mf_mcp_server_t* srv,
                      const char*            uri_or_null,
                      bool                   list_templates,
                      char*                  err_buf,
                      size_t                 err_cap)
{
    bool  use_stdio_pool = (srv->transport == MCP_TRANSPORT_STDIO && coding_local_mcp_is_pool_enabled());
    bool  use_http_pool = (srv->transport == MCP_TRANSPORT_HTTP && coding_local_mcp_is_pool_enabled());
    char* res = NULL;
    if (use_stdio_pool) {
        int64_t sid = coding_lmcp_pool_server_id(srv);
        for (int attempt = 0; attempt < 2 && !res; attempt++) {
            if (err_buf && err_cap > 0) {
                err_buf[0] = '\0';
            }
            mf_mcp_client_t* client = mf_mcp_stdio_pool_acquire(1, sid, srv, err_buf, err_cap);
            if (!client) {
                break;
            }
            coding_lmcp_attach_client_hooks(client, srv, NULL);
            res = uri_or_null
                      ? mf_mcp_client_read_resource(client, uri_or_null, err_buf, err_cap)
                      : (list_templates
                             ? mf_mcp_client_list_resource_templates(client, err_buf, err_cap)
                             : mf_mcp_client_list_resources(client, err_buf, err_cap));
            if (res) {
                mf_mcp_stdio_pool_release(client);
            } else {
                mf_mcp_stdio_pool_discard(client);
            }
        }
    } else if (use_http_pool) {
        for (int attempt = 0; attempt < 2 && !res; attempt++) {
            if (err_buf && err_cap > 0) {
                err_buf[0] = '\0';
            }
            mf_mcp_client_t* client = coding_lmcp_http_pool_acquire(srv, err_buf, err_cap);
            if (!client) {
                break;
            }
            coding_lmcp_attach_client_hooks(client, srv, NULL);
            res = uri_or_null
                      ? mf_mcp_client_read_resource(client, uri_or_null, err_buf, err_cap)
                      : (list_templates
                             ? mf_mcp_client_list_resource_templates(client, err_buf, err_cap)
                             : mf_mcp_client_list_resources(client, err_buf, err_cap));
            coding_lmcp_http_pool_release(client, res == NULL);
        }
    } else {
        mf_mcp_client_t* client = mf_mcp_client_new(srv);
        if (!client) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "failed to allocate local MCP client");
            }
            return NULL;
        }
        coding_lmcp_attach_client_hooks(client, srv, NULL);
        if (mf_mcp_client_initialize(client, err_buf, err_cap) != 0) {
            mf_mcp_client_free(client);
            return NULL;
        }
        res = uri_or_null ? mf_mcp_client_read_resource(client, uri_or_null, err_buf, err_cap)
                          : (list_templates
                                 ? mf_mcp_client_list_resource_templates(client, err_buf, err_cap)
                                 : mf_mcp_client_list_resources(client, err_buf, err_cap));
        mf_mcp_client_free(client);
    }
    return res;
}

static char*
call_mcp_server_fn(const mf_mcp_server_t* srv,
                   const char*            uri_or_null,
                   char*                  err_buf,
                   size_t                 err_cap)
{
    return call_mcp_server_fn_ex(srv, uri_or_null, false, err_buf, err_cap);
}

char*
coding_local_mcp_list_resources(const char* workspace_root,
                                const char* server_filter,
                                char*       err_buf,
                                size_t      err_cap)
{
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    coding_lmcp_cfg_t cfg;
    coding_lmcp_load_all_servers(workspace_root, &cfg);
    csilk_json_t* all = csilk_json_array();
    bool          found_filter = false;
    bool          has_filter = (server_filter && server_filter[0]);

    for (size_t i = 0; i < cfg.count; i++) {
        const mf_mcp_server_t* srv = &cfg.servers[i];
        if (!srv->enabled) {
            continue;
        }
        if (has_filter && strcmp(srv->name, server_filter) != 0) {
            continue;
        }
        found_filter = true;
        char  serr[256] = {0};
        char* raw = call_mcp_server_fn(srv, NULL, serr, sizeof(serr));
        if (!raw) {
            if (has_filter) {
                csilk_json_free(all);
                if (err_buf && err_cap > 0) {
                    snprintf(err_buf, err_cap, "%s", serr[0] ? serr : "resources/list failed");
                }
                return NULL;
            }
            continue;
        }
        csilk_json_t* parsed = csilk_json_parse(raw);
        free(raw);
        const csilk_json_t* rarr = parsed ? csilk_json_get_array(parsed, "resources") : NULL;
        if (rarr && csilk_json_is_array(rarr)) {
            size_t rn = csilk_json_array_size(rarr);
            for (size_t ri = 0; ri < rn; ri++) {
                const csilk_json_t* it = csilk_json_array_get(rarr, ri);
                csilk_json_t*       cp = it ? csilk_json_copy(it) : NULL;
                if (cp && csilk_json_is_object(cp)) {
                    csilk_json_add_string(cp, "server", srv->name);
                    csilk_json_array_append(all, cp);
                } else {
                    csilk_json_free(cp);
                }
            }
        }
        csilk_json_free(parsed);
    }

    if (has_filter && !found_filter) {
        csilk_json_free(all);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "MCP server '%s' not found or disabled", server_filter);
        }
        return NULL;
    }

    csilk_json_t* out = csilk_json_object();
    csilk_json_add_bool(out, "ok", true);
    csilk_json_add_array(out, "resources", all);
    char* s = csilk_json_serialize(out, NULL);
    csilk_json_free(out);
    return s;
}

char*
coding_local_mcp_list_resource_templates(const char* workspace_root,
                                         const char* server_filter,
                                         char*       err_buf,
                                         size_t      err_cap)
{
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    coding_lmcp_cfg_t cfg;
    coding_lmcp_load_all_servers(workspace_root, &cfg);
    csilk_json_t* all = csilk_json_array();
    bool          found_filter = false;
    bool          has_filter = (server_filter && server_filter[0]);

    for (size_t i = 0; i < cfg.count; i++) {
        const mf_mcp_server_t* srv = &cfg.servers[i];
        if (!srv->enabled) {
            continue;
        }
        if (has_filter && strcmp(srv->name, server_filter) != 0) {
            continue;
        }
        found_filter = true;
        char  serr[256] = {0};
        char* raw = call_mcp_server_fn_ex(srv, NULL, true, serr, sizeof(serr));
        if (!raw) {
            if (has_filter) {
                csilk_json_free(all);
                if (err_buf && err_cap > 0) {
                    snprintf(err_buf,
                             err_cap,
                             "%s",
                             serr[0] ? serr : "resources/templates/list failed");
                }
                return NULL;
            }
            continue;
        }
        csilk_json_t*       parsed = csilk_json_parse(raw);
        free(raw);
        const csilk_json_t* rarr = parsed ? csilk_json_get_array(parsed, "resourceTemplates") : NULL;
        if (!rarr || !csilk_json_is_array(rarr)) {
            rarr = parsed ? csilk_json_get_array(parsed, "resource_templates") : NULL;
        }
        if (rarr && csilk_json_is_array(rarr)) {
            size_t rn = csilk_json_array_size(rarr);
            for (size_t ri = 0; ri < rn; ri++) {
                const csilk_json_t* it = csilk_json_array_get(rarr, ri);
                csilk_json_t*       cp = it ? csilk_json_copy(it) : NULL;
                if (cp && csilk_json_is_object(cp)) {
                    csilk_json_add_string(cp, "server", srv->name);
                    csilk_json_array_append(all, cp);
                } else {
                    csilk_json_free(cp);
                }
            }
        }
        csilk_json_free(parsed);
    }

    if (has_filter && !found_filter) {
        csilk_json_free(all);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "MCP server '%s' not found or disabled", server_filter);
        }
        return NULL;
    }

    csilk_json_t* out = csilk_json_object();
    csilk_json_add_bool(out, "ok", true);
    csilk_json_add_array(out, "resource_templates", all);
    char* s = csilk_json_serialize(out, NULL);
    csilk_json_free(out);
    return s;
}

char*
coding_local_mcp_read_resource(const char* workspace_root,
                               const char* server_name,
                               const char* uri,
                               char*       err_buf,
                               size_t      err_cap)
{
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!server_name || !server_name[0] || !uri || !uri[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "server and uri are required");
        }
        return NULL;
    }
    coding_lmcp_cfg_t cfg;
    coding_lmcp_load_all_servers(workspace_root, &cfg);
    const mf_mcp_server_t* srv = coding_lmcp_find_server_by_name(&cfg, server_name);
    if (!srv || !srv->enabled) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "MCP server '%s' not found or disabled", server_name);
        }
        return NULL;
    }
    char* raw = call_mcp_server_fn(srv, uri, err_buf, err_cap);
    if (!raw) {
        return NULL;
    }
    csilk_json_t* parsed = csilk_json_parse(raw);
    csilk_json_t* out = csilk_json_object();
    csilk_json_add_bool(out, "ok", true);
    csilk_json_add_string(out, "server", server_name);
    csilk_json_add_string(out, "uri", uri);
    if (parsed) {
        csilk_json_add_object(out, "result", parsed);
    } else {
        csilk_json_add_string(out, "result", raw);
    }
    free(raw);
    char* s = csilk_json_serialize(out, NULL);
    csilk_json_free(out);
    return s;
}
