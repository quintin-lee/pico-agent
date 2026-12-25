#include "services/ai/coding/mcp/coding_local_mcp_priv.h"
#include "services/ai/tools/mcp/mcp_stdio_pool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
