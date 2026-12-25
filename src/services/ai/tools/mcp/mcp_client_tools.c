#include "services/ai/tools/mcp/mcp_client_priv.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static bool
mcp_is_valid_fn_char(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '-';
}

void
mf_mcp_format_qualified_name(int64_t server_id, const char* tool_name, char* out, size_t out_cap)
{
    if (!out || out_cap == 0) {
        return;
    }
    const char* raw = (tool_name && tool_name[0]) ? tool_name : "tool";
    char        san[192];
    size_t      si = 0;
    for (const char* p = raw; *p && si + 1 < sizeof(san); p++) {
        unsigned char c = (unsigned char)*p;
        san[si++] = mcp_is_valid_fn_char(c) ? (char)c : '_';
    }
    if (si == 0) {
        memcpy(san, "tool", 4);
        si = 4;
    }
    san[si] = '\0';

    char full[256];
    int  n = snprintf(full, sizeof(full), "mcp__%lld__%s", (long long)server_id, san);
    if (n < 0) {
        out[0] = '\0';
        return;
    }
    size_t full_len = (size_t)n < sizeof(full) ? (size_t)n : sizeof(full) - 1;
    size_t max_len = MF_MCP_LLM_TOOL_NAME_MAX;
    if (out_cap - 1 < max_len) {
        max_len = out_cap - 1;
    }
    if (full_len <= max_len) {
        memcpy(out, full, full_len);
        out[full_len] = '\0';
        return;
    }

    char key[256];
    int  kn = snprintf(key, sizeof(key), "%lld\x1f%s", (long long)server_id, raw);
    size_t klen = (kn > 0) ? ((size_t)kn < sizeof(key) ? (size_t)kn : sizeof(key) - 1) : 0;
    uint32_t h = 2166136261U;
    for (size_t i = 0; i < klen; i++) {
        h ^= (unsigned char)key[i];
        h *= 16777619U;
    }

    char   suffix[16];
    int    sn = snprintf(suffix, sizeof(suffix), "_%08x", h);
    size_t slen = (sn > 0) ? (size_t)sn : 0;
    if (slen >= out_cap) {
        out[0] = '\0';
        return;
    }
    size_t plen = max_len > slen ? (max_len - slen) : 0;
    if (plen > full_len) {
        plen = full_len;
    }
    char prefix[MF_MCP_LLM_TOOL_NAME_MAX + 1];
    memcpy(prefix, full, plen);
    prefix[plen] = '\0';
    memcpy(out, prefix, plen);
    memcpy(out + plen, suffix, slen);
    out[plen + slen] = '\0';
}

int
mf_mcp_client_list_tools(mf_mcp_client_t*       c,
                         int64_t                server_id,
                         int64_t                user_id,
                         mf_mcp_server_tool_t** out_tools,
                         size_t*                out_count)
{
    if (!c || !out_tools || !out_count) {
        return -1;
    }
    *out_tools = NULL;
    *out_count = 0;

    mf_mcp_server_tool_t* arr = NULL;
    size_t                kept = 0;
    size_t                cap = 0;
    char*                 cursor = NULL;

    for (int page = 0; page < 10; page++) {
        csilk_json_t* params = NULL;
        if (cursor && cursor[0]) {
            params = csilk_json_object();
            csilk_json_add_string(params, "cursor", cursor);
        }
        char* req = mf_mcp_client_priv_build_request("tools/list", params);
        csilk_json_free(params);
        free(cursor);
        cursor = NULL;
        if (!req) {
            free(arr);
            return -1;
        }

        char  err[256] = {0};
        char* resp = NULL;
        if (c->server->transport == MCP_TRANSPORT_HTTP) {
            int http_code = 0;
            resp = mf_mcp_http_call(
                c, req, c->server->timeout_ms, NULL, err, sizeof(err), &http_code);
        } else {
            resp = mf_mcp_stdio_call(c, req, err, sizeof(err));
        }
        free(req);
        if (!resp) {
            free(arr);
            return -1;
        }

        csilk_json_t* rj = csilk_json_parse(resp);
        free(resp);
        if (!rj) {
            free(arr);
            return -1;
        }
        csilk_json_t* result = csilk_json_get(rj, "result");
        csilk_json_t* tools_arr = result ? csilk_json_get(result, "tools") : NULL;
        if (!result || !tools_arr || !csilk_json_is_array(tools_arr)) {
            csilk_json_free(rj);
            free(arr);
            return -1;
        }

        size_t count = csilk_json_array_size(tools_arr);
        if (kept + count + 1 > cap) {
            size_t ncap = (cap == 0) ? (count + 8) : (cap * 2 + count);
            mf_mcp_server_tool_t* grown =
                (mf_mcp_server_tool_t*)realloc(arr, ncap * sizeof(mf_mcp_server_tool_t));
            if (!grown) {
                csilk_json_free(rj);
                free(arr);
                return -1;
            }
            arr = grown;
            cap = ncap;
        }

        time_t    now = time(NULL);
        struct tm tm;
        gmtime_r(&now, &tm);
        char ts[32] = {0};
        /* Match mcp_bridge.c TTL parser strptime("%Y-%m-%d %H:%M:%S") */
        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);

        for (size_t i = 0; i < count; i++) {
            const csilk_json_t*   t = csilk_json_array_get(tools_arr, i);
            mf_mcp_server_tool_t* e = &arr[kept];
            memset(e, 0, sizeof(*e));
            e->server_id = server_id;
            e->user_id = user_id;

            const csilk_json_t* name_j = csilk_json_get(t, "name");
            if (name_j && csilk_json_is_string(name_j)) {
                snprintf(e->tool_name, sizeof(e->tool_name), "%s", csilk_json_string_value(name_j));
            }
            if (!e->tool_name[0]) {
                continue;
            }
            kept++;
            mf_mcp_format_qualified_name(
                server_id, e->tool_name, e->qualified_name, sizeof(e->qualified_name));

            const csilk_json_t* desc_j = csilk_json_get(t, "description");
            if (desc_j && csilk_json_is_string(desc_j)) {
                const char* dv = csilk_json_string_value(desc_j);
                size_t      dl = strlen(dv);
                if (dl >= sizeof(e->description)) {
                    dl = sizeof(e->description) - 1;
                }
                memcpy(e->description, dv, dl);
            }

            const csilk_json_t* input_j = csilk_json_get(t, "inputSchema");
            char                name_low[128];
            size_t              nlen = strlen(e->tool_name);
            if (nlen >= sizeof(name_low)) {
                nlen = sizeof(name_low) - 1;
            }
            for (size_t k = 0; k < nlen; k++) {
                name_low[k] = (char)tolower((unsigned char)e->tool_name[k]);
            }
            name_low[nlen] = '\0';
            bool heuristic_mut =
                (strstr(name_low, "delete") || strstr(name_low, "update") ||
                 strstr(name_low, "create") || strstr(name_low, "insert") ||
                 strstr(name_low, "send") || strstr(name_low, "submit") ||
                 strstr(name_low, "publish") || strstr(name_low, "pay") ||
                 strstr(name_low, "transfer") || strstr(name_low, "write"));
            if (input_j) {
                size_t slen = 0;
                char*  sstr = csilk_json_serialize(input_j, &slen);
                size_t scap = sizeof(e->input_schema) - 1;
                if (sstr) {
                    if (slen <= scap) {
                        memcpy(e->input_schema, sstr, slen);
                        e->input_schema[slen] = '\0';
                    } else {
                        snprintf(e->input_schema, sizeof(e->input_schema), "{}");
                    }
                    char   lower[1024];
                    size_t len = slen < sizeof(lower) - 1 ? slen : sizeof(lower) - 1;
                    for (size_t k = 0; k < len; k++) {
                        lower[k] = (char)tolower((unsigned char)sstr[k]);
                    }
                    lower[len] = '\0';
                    if (strstr(lower, "write") || strstr(lower, "delete") ||
                        strstr(lower, "update") || strstr(lower, "mutation") ||
                        strstr(lower, "submit")) {
                        heuristic_mut = true;
                    }
                    free(sstr);
                }
            }

            /* Prefer MCP ToolAnnotations (readOnlyHint / destructiveHint) over name heuristics */
            const csilk_json_t* ann = csilk_json_get_object(t, "annotations");
            const csilk_json_t* ro_hint = ann ? csilk_json_get(ann, "readOnlyHint") : NULL;
            const csilk_json_t* de_hint = ann ? csilk_json_get(ann, "destructiveHint") : NULL;
            if (de_hint && csilk_json_is_bool(de_hint) && csilk_json_bool_value(de_hint)) {
                e->is_mutation = 1;
                snprintf(e->risk_level, sizeof(e->risk_level), "high");
            } else if (ro_hint && csilk_json_is_bool(ro_hint)) {
                e->is_mutation = csilk_json_bool_value(ro_hint) ? 0 : 1;
                snprintf(e->risk_level, sizeof(e->risk_level), e->is_mutation ? "medium" : "low");
            } else {
                e->is_mutation = heuristic_mut ? 1 : 0;
                snprintf(e->risk_level, sizeof(e->risk_level), e->is_mutation ? "medium" : "low");
            }
            snprintf(e->fetched_at, sizeof(e->fetched_at), "%s", ts);
        }

        const char* next_c = csilk_json_get_string(result, "nextCursor");
        if (next_c && next_c[0] && count > 0) {
            cursor = strdup(next_c);
        }
        csilk_json_free(rj);
        if (!cursor) {
            break;
        }
    }
    free(cursor);

    if (!arr) {
        arr = (mf_mcp_server_tool_t*)calloc(1, sizeof(mf_mcp_server_tool_t));
    }
    *out_tools = arr;
    *out_count = kept;
    return 0;
}
