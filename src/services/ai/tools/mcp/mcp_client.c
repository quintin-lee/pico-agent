#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "services/ai/tools/mcp/mcp_client_internal.h"
#include <openssl/crypto.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <ctype.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>

static atomic_llong s_mcp_req_id = 1;

/* Construct a JSON-RPC 2.0 request frame {jsonrpc, id, method, params}, returning a heap-allocated JSON string */
static char*
build_request(const char* method, const csilk_json_t* params)
{
    csilk_json_t* frame = csilk_json_object();
    if (!frame) {
        return NULL;
    }
    int64_t req_id = atomic_fetch_add(&s_mcp_req_id, 1);
    csilk_json_add_string(frame, "jsonrpc", "2.0");
    csilk_json_add_int(frame, "id", req_id);
    csilk_json_add_string(frame, "method", method ? method : "");
    csilk_json_t* params_copy = params ? csilk_json_copy(params) : csilk_json_object();
    csilk_json_add_object(frame, "params", params_copy); /* add_object takes ownership */
    char* out = csilk_json_serialize(frame, NULL);
    csilk_json_free(frame);
    return out;
}

/* Construct a JSON-RPC 2.0 notification frame (no id) */
static char*
build_notification(const char* method, const csilk_json_t* params)
{
    csilk_json_t* frame = csilk_json_object();
    if (!frame) {
        return NULL;
    }
    csilk_json_add_string(frame, "jsonrpc", "2.0");
    csilk_json_add_string(frame, "method", method ? method : "");
    csilk_json_t* params_copy = params ? csilk_json_copy(params) : csilk_json_object();
    csilk_json_add_object(frame, "params", params_copy);
    char* out = csilk_json_serialize(frame, NULL);
    csilk_json_free(frame);
    return out;
}

bool
mf_mcp_is_sensitive_env(const char* entry)
{
    if (!entry) {
        return true;
    }
    const char* eq = strchr(entry, '=');
    size_t      key_len = eq ? (size_t)(eq - entry) : strlen(entry);
    char        key[128];
    if (key_len >= sizeof(key)) {
        key_len = sizeof(key) - 1;
    }
    for (size_t i = 0; i < key_len; i++) {
        char c = entry[i];
        if (c >= 'a' && c <= 'z') {
            c -= 32;
        }
        key[i] = c;
    }
    key[key_len] = '\0';

    if (strncmp(key, "LD_", 3) == 0 || strncmp(key, "DYLD_", 5) == 0 ||
        strcmp(key, "NODE_OPTIONS") == 0 || strcmp(key, "PYTHONPATH") == 0 ||
        strcmp(key, "PYTHONHOME") == 0 || strcmp(key, "PERL5OPT") == 0 ||
        strcmp(key, "RUBYOPT") == 0 || strcmp(key, "OPENSSL_CONF") == 0 ||
        strcmp(key, "BASH_ENV") == 0 || strcmp(key, "SHELLOPTS") == 0 ||
        strcmp(key, "BASHOPTS") == 0) {
        return true;
    }

    if (strstr(key, "SECRET") || strstr(key, "KEY") || strstr(key, "PASSWORD") ||
        strstr(key, "PASSWD") || strstr(key, "TOKEN") || strstr(key, "DSN") ||
        strstr(key, "PICO_AGENT") || strstr(key, "DATABASE") || strstr(key, "AUTH") ||
        strstr(key, "CREDENTIAL") || strstr(key, "PRIVATE") || strstr(key, "COOKIE") ||
        strstr(key, "SESSION") || strstr(key, "PROXY")) {
        return true;
    }
    return false;
}

/* Blacklist high-risk injected environment variables in env_json (LD_* / PATH / DYLD_* / interpreter preload
 * options / those containing control chars or sensitive keys), preventing dynamic library hijacking or command
 * injection against the child process via DB-configured env_json. */
static bool
is_blocked_custom_env_key(const char* key)
{
    if (!key || !key[0]) {
        return true;
    }
    char   upper[128];
    size_t len = strlen(key);
    if (len >= sizeof(upper)) {
        return true;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)key[i];
        if (ch == '=' || ch == '\r' || ch == '\n' || ch < 0x20 || ch == 0x7f) {
            return true;
        }
        if (ch >= 'a' && ch <= 'z') {
            ch = (unsigned char)(ch - 32);
        }
        upper[i] = (char)ch;
    }
    upper[len] = '\0';

    if (strncmp(upper, "LD_", 3) == 0 || strncmp(upper, "DYLD_", 5) == 0) {
        return true;
    }
    if (strcmp(upper, "PATH") == 0 || strcmp(upper, "IFS") == 0 || strcmp(upper, "BASH_ENV") == 0 ||
        strcmp(upper, "ENV") == 0 || strcmp(upper, "CDPATH") == 0 || strcmp(upper, "SHELL") == 0 ||
        strcmp(upper, "SHELLOPTS") == 0 || strcmp(upper, "BASHOPTS") == 0 ||
        strcmp(upper, "PYTHONHOME") == 0 || strcmp(upper, "PYTHONPATH") == 0 ||
        strcmp(upper, "NODE_OPTIONS") == 0 || strcmp(upper, "PERL5OPT") == 0 ||
        strcmp(upper, "RUBYOPT") == 0 || strcmp(upper, "OPENSSL_CONF") == 0) {
        return true;
    }
    /* Do NOT apply mf_mcp_is_sensitive_env() to explicitly configured MCP env keys:
       inherited host secrets are scrubbed separately, while users must be able to pass
       GITHUB_PERSONAL_ACCESS_TOKEN, DATABASE_URL, OPENAI_API_KEY, etc. in MCP config. */
    return false;
}

bool
mf_mcp_env_key_is_blocked(const char* key)
{
    return is_blocked_custom_env_key(key);
}

mf_mcp_client_t*
mf_mcp_client_new(const mf_mcp_server_t* server)
{
    if (!server) {
        return NULL;
    }
    mf_mcp_client_t* c = calloc(1, sizeof(mf_mcp_client_t));
    if (!c) {
        return NULL;
    }
    memcpy(&c->server_storage, server, sizeof(c->server_storage));
    c->server = &c->server_storage;
    c->session_id = NULL;
    c->read_fd = -1;
    c->write_fd = -1;
    c->err_fd = -1;
    c->child_pid = 0;
    c->framer.head = 0;
    c->framer.tail = 0;
    c->last_error[0] = '\0';
    return c;
}

void
mf_mcp_client_set_cancel_token(mf_mcp_client_t* c, const volatile bool* cancel_token)
{
    if (c) {
        c->cancel_token = cancel_token;
    }
}

void
mf_mcp_client_free(mf_mcp_client_t* c)
{
    if (!c) {
        return;
    }
    /* stdio child process cleanup: prefer terminating the whole process group (-pid), SIGTERM -> poll up to 500ms -> SIGKILL */
    if (c->child_pid > 0) {
        if (kill(-c->child_pid, SIGTERM) != 0) {
            (void)kill(c->child_pid, SIGTERM);
        }
        int st = 0;
        int exited = 0;
        for (int w = 0; w < 50; w++) {
            pid_t r = waitpid(c->child_pid, &st, WNOHANG);
            if (r > 0 || (r == -1 && errno == ECHILD)) {
                exited = 1;
                break;
            }
            usleep(10000); /* 10ms */
        }
        if (!exited) {
            if (kill(-c->child_pid, SIGKILL) != 0) {
                (void)kill(c->child_pid, SIGKILL);
            }
            pid_t wr;
            do {
                wr = waitpid(c->child_pid, &st, 0);
            } while (wr == -1 && errno == EINTR);
        }
        c->child_pid = 0;
    }
    if (c->read_fd >= 0) {
        close(c->read_fd);
    }
    if (c->write_fd >= 0) {
        close(c->write_fd);
    }
    if (c->err_fd >= 0) {
        close(c->err_fd);
    }
    free(c->session_id);
    OPENSSL_cleanse(c->oauth_bearer, sizeof(c->oauth_bearer));
    free(c);
}

void
mf_mcp_client_set_elicitation_handler(mf_mcp_client_t*        c,
                                      mf_mcp_elicitation_cb_t cb,
                                      void*                   user_data)
{
    if (!c) {
        return;
    }
    c->elicitation_cb = cb;
    c->elicitation_udata = user_data;
}

void
mf_mcp_client_set_oauth_bearer(mf_mcp_client_t* c, const char* token)
{
    if (!c) {
        return;
    }
    OPENSSL_cleanse(c->oauth_bearer, sizeof(c->oauth_bearer));
    if (token && token[0]) {
        snprintf(c->oauth_bearer, sizeof(c->oauth_bearer), "%s", token);
    }
}

/* -------------------------------------------------------------------------- */
/* High-level API                                                                    */
/* -------------------------------------------------------------------------- */

int
mf_mcp_client_initialize(mf_mcp_client_t* c, char* out_err, size_t err_sz)
{
    if (!c) {
        return -1;
    }
    /* initialize request */
    csilk_json_t* params = csilk_json_object();
    csilk_json_t* client_info = csilk_json_object();
    csilk_json_add_string(client_info, "name", "pico-agent");
    csilk_json_add_string(client_info, "version", "1.0.0");
    csilk_json_add_object(params, "clientInfo", client_info);
    csilk_json_add_string(params, "protocolVersion", c->elicitation_cb ? "2025-06-18" : "2024-11-05");
    /* capabilities is a required field of initialize.params in MCP spec: even when the client declares
       no capabilities it must pass an empty object {}. */
    csilk_json_t* caps = csilk_json_object();
    if (c->elicitation_cb) {
        csilk_json_add_object(caps, "elicitation", csilk_json_object());
    }
    csilk_json_add_object(params, "capabilities", caps);

    char* req = build_request("initialize", params);
    csilk_json_free(params);
    if (!req) {
        snprintf(out_err, err_sz, "build initialize frame failed");
        return -1;
    }

    int ok = -1;
    if (c->server->transport == MCP_TRANSPORT_HTTP) {
        char  err[256] = {0};
        int   http_code = 0;
        char* resp =
            mf_mcp_http_call(c, req, c->server->timeout_ms, NULL, err, sizeof(err), &http_code);
        if (!resp) {
            snprintf(out_err, err_sz, "%s", err);
            free(req);
            return -1;
        }
        csilk_json_t* rj = csilk_json_parse(resp);
        if (rj && csilk_json_get(rj, "result")) {
            ok = 0;
        } else {
            snprintf(out_err, err_sz, "initialize: no result (http=%d)", http_code);
        }
        if (rj) {
            csilk_json_free(rj);
        }
        free(resp);
    } else {
        char  err[256] = {0};
        char* resp = mf_mcp_stdio_call(c, req, err, sizeof(err));
        if (!resp) {
            snprintf(out_err, err_sz, "%s", err);
        } else {
            csilk_json_t* rj = csilk_json_parse(resp);
            if (rj && csilk_json_get(rj, "result")) {
                ok = 0;
            } else {
                snprintf(out_err, err_sz, "initialize: no result");
            }
            if (rj) {
                csilk_json_free(rj);
            }
            free(resp);
        }
    }
    free(req);

    if (ok == 0) {
        /* MCP handshake complete: send notifications/initialized */
        char* notif = build_notification("notifications/initialized", NULL);
        if (notif) {
            if (c->server->transport == MCP_TRANSPORT_HTTP) {
                char  nerr[256] = {0};
                int   ncode = 0;
                char* nresp = mf_mcp_http_call(
                    c, notif, c->server->timeout_ms, NULL, nerr, sizeof(nerr), &ncode);
                if (nresp) {
                    free(nresp);
                }
            } else if (c->write_fd >= 0) {
                int timeout_ms =
                    (c->server && c->server->timeout_ms > 0) ? c->server->timeout_ms : 30000;
                int64_t deadline_ms = mf_mcp_monotonic_ms() + (int64_t)timeout_ms;
                size_t  notif_len = strlen(notif);
                size_t  nframe_len = notif_len + 1;
                char*   nframe = malloc(nframe_len + 1);
                if (nframe) {
                    memcpy(nframe, notif, notif_len);
                    nframe[notif_len] = '\n';
                    nframe[nframe_len] = '\0';
                    (void)mf_mcp_stdio_write_all(
                        c->write_fd, nframe, nframe_len, deadline_ms, NULL, 0);
                    free(nframe);
                }
            }
            free(notif);
        }
    }

    return ok;
}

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
        char* req = build_request("tools/list", params);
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
            bool                heuristic_mut = false;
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
                    heuristic_mut =
                        (strstr(lower, "write") || strstr(lower, "delete") ||
                         strstr(lower, "update") || strstr(lower, "mutation") ||
                         strstr(lower, "submit") || strstr(e->tool_name, "delete") ||
                         strstr(e->tool_name, "update") || strstr(e->tool_name, "create") ||
                         strstr(e->tool_name, "insert") || strstr(e->tool_name, "send") ||
                         strstr(e->tool_name, "submit") || strstr(e->tool_name, "publish") ||
                         strstr(e->tool_name, "pay") || strstr(e->tool_name, "transfer"));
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
    char* req = build_request("tools/call", params);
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
    char* req = build_request(method, (csilk_json_t*)params);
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
