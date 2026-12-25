#include "services/ai/tools/mcp/mcp_client_priv.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char*
mf_mcp_client_call_tool(
    mf_mcp_client_t* c, const char* tool_name, const char* args_json, char* out_err, size_t err_sz)
{
    if (!c) {
        return NULL;
    }
    csilk_json_t* params = csilk_json_object();
    csilk_json_add_string(params, "name", tool_name ? tool_name : "");
    if (args_json && args_json[0]) {
        csilk_json_t* args = csilk_json_parse(args_json);
        if (args) {
            csilk_json_add_object(params, "arguments", args); /* Transfer into ownership */
        } else {
            csilk_json_add_string(params, "arguments", args_json);
        }
    }
    char* req = mf_mcp_client_priv_build_request("tools/call", params);
    csilk_json_free(params);
    if (!req) {
        return NULL;
    }

    char  err[256] = {0};
    char* resp = NULL;
    if (c->server->transport == MCP_TRANSPORT_HTTP) {
        int http_code = 0;
        resp = mf_mcp_http_call(c, req, c->server->timeout_ms, NULL, err, sizeof(err), &http_code);
    } else {
        resp = mf_mcp_stdio_call(c, req, err, sizeof(err));
    }
    free(req);
    if (!resp) {
        snprintf(out_err, err_sz, "%s", err);
        return NULL;
    }

    /* Extract content[0].text from the response result */
    csilk_json_t* rj = csilk_json_parse(resp);
    free(resp);
    if (!rj) {
        snprintf(out_err, err_sz, "tools/call response invalid JSON");
        return NULL;
    }
    csilk_json_t* result = csilk_json_get(rj, "result");
    if (!result) {
        csilk_json_t* err_node = csilk_json_get(rj, "error");
        size_t        elen = 0;
        char*         estr =
            err_node ? csilk_json_serialize(err_node, &elen) : strdup("{\"error\":\"remote\"}");
        const char* emsg = NULL;
        if (err_node && csilk_json_is_object(err_node)) {
            emsg = csilk_json_get_string(err_node, "message");
        }
        snprintf(out_err, err_sz, "%s", (emsg && emsg[0]) ? emsg : (estr ? estr : "remote error"));
        csilk_json_free(rj);
        if (estr) {
            return estr;
        }
        return strdup("{\"error\":\"remote\"}");
    }

    /* Check CallToolResult.isError (MCP spec) */
    const csilk_json_t* is_err_node = csilk_json_get(result, "isError");
    bool                is_tool_err = false;
    if (is_err_node) {
        if (csilk_json_is_bool(is_err_node)) {
            is_tool_err = csilk_json_bool_value(is_err_node);
        } else if (csilk_json_is_number(is_err_node)) {
            is_tool_err = (csilk_json_number_value(is_err_node) != 0);
        }
    }

    /* Aggregate all result.content[] items plus optional structuredContent */
    csilk_json_t* content = csilk_json_get(result, "content");
    csilk_json_t* structured = csilk_json_get(result, "structuredContent");
    if (content && csilk_json_is_array(content) && csilk_json_array_size(content) > 0) {
        size_t nitems = csilk_json_array_size(content);
        size_t out_cap = 1024;
        size_t out_len = 0;
        char*  out = (char*)malloc(out_cap);
        if (out) {
            out[0] = '\0';
            for (size_t i = 0; i < nitems; i++) {
                const csilk_json_t* item = csilk_json_array_get(content, i);
                if (!item || !csilk_json_is_object(item)) {
                    continue;
                }
                const char* itype = csilk_json_get_string(item, "type");
                const char* text = csilk_json_get_string(item, "text");
                char        part_buf[512];
                const char* part = NULL;
                if (text && text[0]) {
                    part = text;
                } else if (itype && strcmp(itype, "image") == 0) {
                    const char* mime = csilk_json_get_string(item, "mimeType");
                    snprintf(part_buf, sizeof(part_buf), "[image: %s]", mime ? mime : "image/*");
                    part = part_buf;
                } else if (itype && strcmp(itype, "resource") == 0) {
                    const csilk_json_t* res_obj = csilk_json_get(item, "resource");
                    const char* uri = res_obj ? csilk_json_get_string(res_obj, "uri") : NULL;
                    const char* rtext = res_obj ? csilk_json_get_string(res_obj, "text") : NULL;
                    if (rtext && rtext[0]) {
                        part = rtext;
                    } else {
                        snprintf(part_buf, sizeof(part_buf), "[resource: %s]", uri ? uri : "unknown");
                        part = part_buf;
                    }
                } else {
                    const char* mime = csilk_json_get_string(item, "mimeType");
                    if (itype && itype[0]) {
                        snprintf(part_buf,
                                 sizeof(part_buf),
                                 "[%s%s%s]",
                                 itype,
                                 mime ? ": " : "",
                                 mime ? mime : "");
                        part = part_buf;
                    }
                }
                if (!part || !part[0]) {
                    continue;
                }
                size_t plen = strlen(part);
                size_t need = out_len + (out_len > 0 ? 1 : 0) + plen + 1;
                if (need > out_cap) {
                    size_t ncap = out_cap * 2;
                    while (ncap < need) {
                        ncap *= 2;
                    }
                    char* nb = (char*)realloc(out, ncap);
                    if (!nb) {
                        break;
                    }
                    out = nb;
                    out_cap = ncap;
                }
                if (out_len > 0) {
                    out[out_len++] = '\n';
                }
                memcpy(out + out_len, part, plen);
                out_len += plen;
                out[out_len] = '\0';
            }
            if (structured && !csilk_json_is_null(structured)) {
                size_t slen = 0;
                char*  sstr = csilk_json_serialize(structured, &slen);
                if (sstr && slen > 0) {
                    size_t need = out_len + (out_len > 0 ? 2 : 0) + slen + 1;
                    if (need > out_cap) {
                        char* nb = (char*)realloc(out, need);
                        if (nb) {
                            out = nb;
                            out_cap = need;
                        }
                    }
                    if (out_len + (out_len > 0 ? 2 : 0) + slen + 1 <= out_cap) {
                        if (out_len > 0) {
                            out[out_len++] = '\n';
                            out[out_len++] = '\n';
                        }
                        memcpy(out + out_len, sstr, slen);
                        out_len += slen;
                        out[out_len] = '\0';
                    }
                }
                free(sstr);
            }
            if (out_len > 0) {
                if (is_tool_err && !out_err[0]) {
                    snprintf(out_err, err_sz, "tool reported error: %.200s", out);
                }
                csilk_json_free(rj);
                return out;
            }
            free(out);
        }
    }
    /* Otherwise serialize the entire result directly */
    char* out = csilk_json_serialize(result, NULL);
    if (is_tool_err && !out_err[0]) {
        snprintf(out_err, err_sz, "tool reported error");
    }
    csilk_json_free(rj);
    return out ? out : strdup("{\"error\":\"empty tools/call result\"}");
}

char*
mf_mcp_client_request(mf_mcp_client_t*    c,
                      const char*         method,
                      const csilk_json_t* params,
                      char*               out_err,
                      size_t              err_sz)
{
    if (out_err && err_sz > 0) {
        out_err[0] = '\0';
    }
    if (!c || !method || !method[0]) {
        if (out_err && err_sz > 0) {
            snprintf(out_err, err_sz, "invalid MCP request arguments");
        }
        return NULL;
    }
    char* req = mf_mcp_client_priv_build_request(method, (csilk_json_t*)params);
    if (!req) {
        if (out_err && err_sz > 0) {
            snprintf(out_err, err_sz, "failed to build MCP request");
        }
        return NULL;
    }
    char  err[256] = {0};
    char* resp = NULL;
    if (c->server->transport == MCP_TRANSPORT_HTTP) {
        int http_code = 0;
        resp = mf_mcp_http_call(c, req, c->server->timeout_ms, NULL, err, sizeof(err), &http_code);
    } else {
        resp = mf_mcp_stdio_call(c, req, err, sizeof(err));
    }
    free(req);
    if (!resp) {
        if (out_err && err_sz > 0) {
            snprintf(out_err, err_sz, "%s", err[0] ? err : "MCP transport failed");
        }
        return NULL;
    }
    csilk_json_t* rj = csilk_json_parse(resp);
    free(resp);
    if (!rj) {
        if (out_err && err_sz > 0) {
            snprintf(out_err, err_sz, "MCP response invalid JSON");
        }
        return NULL;
    }
    csilk_json_t* result = csilk_json_get(rj, "result");
    if (!result) {
        const csilk_json_t* err_node = csilk_json_get(rj, "error");
        const char* emsg = (err_node && csilk_json_is_object(err_node))
                               ? csilk_json_get_string(err_node, "message")
                               : NULL;
        if (out_err && err_sz > 0) {
            snprintf(out_err, err_sz, "%s", (emsg && emsg[0]) ? emsg : "MCP RPC error");
        }
        csilk_json_free(rj);
        return NULL;
    }
    char* out = csilk_json_serialize(result, NULL);
    csilk_json_free(rj);
    return out;
}

char*
mf_mcp_client_list_resources(mf_mcp_client_t* c, char* out_err, size_t err_sz)
{
    csilk_json_t* params = csilk_json_object();
    char*         res = mf_mcp_client_request(c, "resources/list", params, out_err, err_sz);
    csilk_json_free(params);
    return res;
}

char*
mf_mcp_client_list_resource_templates(mf_mcp_client_t* c, char* out_err, size_t err_sz)
{
    csilk_json_t* params = csilk_json_object();
    char*         res =
        mf_mcp_client_request(c, "resources/templates/list", params, out_err, err_sz);
    csilk_json_free(params);
    return res;
}

char*
mf_mcp_client_read_resource(mf_mcp_client_t* c,
                            const char*      uri,
                            char*            out_err,
                            size_t           err_sz)
{
    if (!uri || !uri[0]) {
        if (out_err && err_sz > 0) {
            snprintf(out_err, err_sz, "resource uri is required");
        }
        return NULL;
    }
    csilk_json_t* params = csilk_json_object();
    csilk_json_add_string(params, "uri", uri);
    char* res = mf_mcp_client_request(c, "resources/read", params, out_err, err_sz);
    csilk_json_free(params);
    return res;
}
