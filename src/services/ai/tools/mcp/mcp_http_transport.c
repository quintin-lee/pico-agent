#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "services/ai/tools/mcp/mcp_client_internal.h"
#include "common/sse_async.h"
#include <openssl/crypto.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>

static void
set_http_err(char* out_err, size_t err_sz, const char* fmt, ...)
{
    if (!out_err || err_sz == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out_err, err_sz, fmt, ap);
    va_end(ap);
}

static size_t
mcp_http_discard_write_cb(void* contents, size_t size, size_t nmemb, void* userp)
{
    (void)contents;
    (void)userp;
    return size * nmemb;
}

static int
mcp_http_cancel_xfer_cb(void*      clientp,
                        curl_off_t dltotal,
                        curl_off_t dlnow,
                        curl_off_t ultotal,
                        curl_off_t ulnow)
{
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    const mf_mcp_client_t* c = (const mf_mcp_client_t*)clientp;
    if ((c && c->cancel_token && *(c->cancel_token)) || mf_sse_async_current_is_closed()) {
        return 1;
    }
    return 0;
}

static bool
http_is_jsonrpc_notification(const csilk_json_t* msg)
{
    if (!msg || !csilk_json_is_object(msg)) {
        return false;
    }
    const csilk_json_t* id_node = csilk_json_get(msg, "id");
    bool has_id = (id_node != NULL && !csilk_json_is_null(id_node));
    bool has_res = (csilk_json_get(msg, "result") != NULL || csilk_json_get(msg, "error") != NULL);
    return !has_id && !has_res;
}

static void
http_reply_elicitation(mf_mcp_client_t* c, const csilk_json_t* req_msg, long timeout_ms)
{
    if (!c || !req_msg) {
        return;
    }
    const csilk_json_t* id_node = csilk_json_get(req_msg, "id");
    if (!id_node || csilk_json_is_null(id_node)) {
        return;
    }
    const csilk_json_t* rparams = csilk_json_get(req_msg, "params");
    char* pjson = rparams ? csilk_json_serialize(rparams, NULL) : strdup("{}");
    char  out_resp[8192] = {0};
    int   erc = -1;
    if (c->elicitation_cb) {
        const char* sname = (c->server && c->server->name[0]) ? c->server->name : "mcp";
        erc = c->elicitation_cb(sname, pjson ? pjson : "{}", out_resp, sizeof(out_resp), c->elicitation_udata);
    }
    free(pjson);
    csilk_json_t* res_obj = (erc == 0 && out_resp[0]) ? csilk_json_parse(out_resp) : NULL;
    if (!res_obj || !csilk_json_is_object(res_obj)) {
        csilk_json_free(res_obj);
        res_obj = csilk_json_object();
        csilk_json_add_string(res_obj, "action", "decline");
    }
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "jsonrpc", "2.0");
    csilk_json_add_object(resp, "id", csilk_json_copy((csilk_json_t*)id_node));
    csilk_json_add_object(resp, "result", res_obj);
    char* rstr = csilk_json_serialize(resp, NULL);
    csilk_json_free(resp);
    if (!rstr) {
        return;
    }
    const mf_mcp_server_t* s = c->server;
    char url_buf[512] = {0};
    char resolve_entry[320] = {0};
    if (s && s->url[0]) {
        snprintf(url_buf, sizeof(url_buf), "%s", s->url);
    }
    if (!s || !url_buf[0] ||
        mf_http_validate_and_resolve_url(url_buf,
                                         sizeof(url_buf),
                                         mf_mcp_config_allow_local(),
                                         false,
                                         resolve_entry,
                                         sizeof(resolve_entry)) != 0) {
        free(rstr);
        return;
    }
    CURL* curl = curl_easy_init();
    if (!curl) {
        free(rstr);
        return;
    }
    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    if (c->session_id && c->session_id[0] && !strpbrk(c->session_id, "\r\n")) {
        char hdr[320];
        snprintf(hdr, sizeof(hdr), "Mcp-Session-Id: %s", c->session_id);
        headers = curl_slist_append(headers, hdr);
    }
    if (c->oauth_bearer[0] && !strpbrk(c->oauth_bearer, "\r\n")) {
        char hdr[1100];
        snprintf(hdr, sizeof(hdr), "Authorization: Bearer %s", c->oauth_bearer);
        headers = curl_slist_append(headers, hdr);
        OPENSSL_cleanse(hdr, sizeof(hdr));
    }
    struct curl_slist* resolve_list = mf_http_curl_apply_security(curl, resolve_entry, NULL, false);
    curl_easy_setopt(curl, CURLOPT_URL, url_buf);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, rstr);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, mcp_http_discard_write_cb);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 4000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms > 0 ? timeout_ms : 15000L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, mcp_http_cancel_xfer_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, c);
    (void)curl_easy_perform(curl);
    if (resolve_list) {
        curl_slist_free_all(resolve_list);
    }
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(rstr);
}

static csilk_json_t*
parse_sse_jsonrpc_response(mf_mcp_client_t* c, const char* body, long timeout_ms)
{
    if (!body || !body[0]) {
        return NULL;
    }
    const char* p = body;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      line_len = nl ? (size_t)(nl - p) : strlen(p);
        while (line_len > 0 && p[line_len - 1] == '\r') {
            line_len--;
        }
        if (line_len >= 5 && strncmp(p, "data:", 5) == 0) {
            const char* payload = p + 5;
            size_t      plen = line_len - 5;
            while (plen > 0 && (*payload == ' ' || *payload == '\t')) {
                payload++;
                plen--;
            }
            if (plen > 0) {
                char* tmp = malloc(plen + 1);
                if (tmp) {
                    memcpy(tmp, payload, plen);
                    tmp[plen] = '\0';
                    csilk_json_t* item = csilk_json_parse(tmp);
                    free(tmp);
                    if (item) {
                        const char* imethod = csilk_json_get_string(item, "method");
                        bool has_res = (csilk_json_get(item, "result") != NULL ||
                                        csilk_json_get(item, "error") != NULL);
                        if (imethod && !has_res && strcmp(imethod, "elicitation/create") == 0) {
                            http_reply_elicitation(c, item, timeout_ms);
                            csilk_json_free(item);
                        } else if (!http_is_jsonrpc_notification(item)) {
                            return item;
                        } else {
                            csilk_json_free(item);
                        }
                    }
                }
            }
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    return NULL;
}

static size_t
curl_header_cb(char* buffer, size_t size, size_t nitems, void* userdata)
{
    mf_mcp_client_t* c = (mf_mcp_client_t*)userdata;
    size_t           total = size * nitems;
    if (!c || total < 16) {
        return total;
    }
    const char* prefix = "mcp-session-id:";
    size_t      plen = strlen(prefix);
    if (strncasecmp(buffer, prefix, plen) == 0) {
        const char* end = buffer + total;
        const char* val = buffer + plen;
        while (val < end && (*val == ' ' || *val == '\t')) {
            val++;
        }
        char   sid[256] = {0};
        size_t idx = 0;
        while (val < end && *val != '\0' && *val != '\r' && *val != '\n' && idx < sizeof(sid) - 1) {
            sid[idx++] = *val++;
        }
        sid[idx] = '\0';
        if (sid[0]) {
            free(c->session_id);
            c->session_id = strdup(sid);
        }
    } else if (strncasecmp(buffer, "www-authenticate:", 17) == 0) {
        const char* end = buffer + total;
        const char* val = buffer + 17;
        while (val < end && (*val == ' ' || *val == '\t')) {
            val++;
        }
        size_t idx = 0;
        while (val < end && *val != '\0' && *val != '\r' && *val != '\n' &&
               idx < sizeof(c->last_www_authenticate) - 1) {
            c->last_www_authenticate[idx++] = *val++;
        }
        c->last_www_authenticate[idx] = '\0';
    }
    return total;
}

/* Check whether it is a custom request header or header containing control characters that must be blocked */
static bool
is_blocked_custom_header(const char* key, const char* val, bool has_secret_ref)
{
    if (!key || !key[0] || !val) {
        return true;
    }
    for (const unsigned char* p = (const unsigned char*)key; *p; p++) {
        if (*p < 0x20 || *p == 0x7f || *p == ':') {
            return true;
        }
    }
    for (const unsigned char* p = (const unsigned char*)val; *p; p++) {
        if (*p < 0x20 || *p == 0x7f) {
            return true;
        }
    }
    if (strcasecmp(key, "Host") == 0 || strcasecmp(key, "Content-Length") == 0 ||
        strcasecmp(key, "Transfer-Encoding") == 0 || strcasecmp(key, "Connection") == 0 ||
        strcasecmp(key, "Upgrade") == 0 || strcasecmp(key, "Proxy-Authorization") == 0 ||
        strcasecmp(key, "Mcp-Session-Id") == 0 ||
        (has_secret_ref && strcasecmp(key, "Authorization") == 0)) {
        return true;
    }
    return false;
}

/* Parse headers_json (of the form {"k":"v",...}) and append to the curl slist */
static void
append_header_json(const char* headers_json, struct curl_slist** headers, bool has_secret_ref)
{
    if (!headers_json || !headers_json[0]) {
        return;
    }
    csilk_json_t* obj = csilk_json_parse(headers_json);
    if (!obj || !csilk_json_is_object(obj)) {
        if (obj) {
            csilk_json_free(obj);
        }
        return;
    }
    /* Iterate over object key-value pairs */
    size_t n = csilk_json_object_size(obj);
    for (size_t i = 0; i < n; i++) {
        const char*         key = csilk_json_object_key(obj, i);
        const csilk_json_t* val = csilk_json_object_val(obj, i);
        if (val && csilk_json_is_string(val)) {
            const char* v = csilk_json_string_value(val);
            if (is_blocked_custom_header(key, v, has_secret_ref)) {
                continue;
            }
            char hdr[600];
            snprintf(hdr, sizeof(hdr), "%s: %s", key, v);
            struct curl_slist* next = curl_slist_append(*headers, hdr);
            OPENSSL_cleanse(hdr, sizeof(hdr));
            if (next) {
                *headers = next;
            }
        }
    }
    csilk_json_free(obj);
}

/* Send a JSON-RPC request to the MCP HTTP endpoint and return the response body (heap-allocated) */
char*
mf_mcp_http_call(mf_mcp_client_t*    c,
                 const char*         request_json,
                 long                timeout_ms,
                 struct curl_slist** out_headers,
                 char*               out_err,
                 size_t              err_sz,
                 int*                out_http_code)
{
    if (out_headers) {
        *out_headers = NULL;
    }
    const mf_mcp_server_t* s = c ? c->server : NULL;
    char                   url_buf[512] = {0};
    if (s && s->url[0]) {
        snprintf(url_buf, sizeof(url_buf), "%s", s->url);
    }
    char resolve_entry[320] = {0};
    if (!s || !url_buf[0] ||
        mf_http_validate_and_resolve_url(url_buf,
                                         sizeof(url_buf),
                                         mf_mcp_config_allow_local(),
                                         false,
                                         resolve_entry,
                                         sizeof(resolve_entry)) != 0) {
        set_http_err(out_err, err_sz, "blocked MCP server URL by SSRF policy");
        return NULL;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        set_http_err(out_err, err_sz, "curl init failed");
        return NULL;
    }

    mf_curl_buf_t chunk = {.data = malloc(1), .size = 0, .cap = 1, .max_bytes = MF_CURL_MAX_8MB};
    if (!chunk.data) {
        curl_easy_cleanup(curl);
        set_http_err(out_err, err_sz, "oom");
        return NULL;
    }
    chunk.data[0] = '\0';

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: application/json, text/event-stream");
    if (c->session_id && c->session_id[0] && !strpbrk(c->session_id, "\r\n")) {
        char hdr[320];
        snprintf(hdr, sizeof(hdr), "Mcp-Session-Id: %s", c->session_id);
        headers = curl_slist_append(headers, hdr);
    }
    /* User custom headers */
    c->last_http_status = 0;
    c->last_www_authenticate[0] = '\0';
    bool has_explicit_auth = (s->secret_ref[0] != '\0') ||
                             (s->headers_json[0] && strcasestr(s->headers_json, "\"authorization\"") != NULL);
    append_header_json(s->headers_json, &headers, s->secret_ref[0] != '\0');
    /* Credentials: when secret_ref is non-empty attach Authorization (whitelist recheck + CRLF blocking + memory wipe) */
    if (s->secret_ref[0] && mf_mcp_secret_ref_valid(s->secret_ref)) {
        char        tok[512];
        const char* t = config_env_get(s->secret_ref, tok, sizeof(tok), "");
        if (t && t[0] && !strpbrk(t, "\r\n")) {
            char hdr[600];
            snprintf(hdr, sizeof(hdr), "Authorization: Bearer %s", t);
            headers = curl_slist_append(headers, hdr);
            OPENSSL_cleanse(hdr, sizeof(hdr));
        }
        OPENSSL_cleanse(tok, sizeof(tok));
    } else if (!has_explicit_auth && c->oauth_bearer[0] && !strpbrk(c->oauth_bearer, "\r\n")) {
        char hdr[1100];
        snprintf(hdr, sizeof(hdr), "Authorization: Bearer %s", c->oauth_bearer);
        headers = curl_slist_append(headers, hdr);
        OPENSSL_cleanse(hdr, sizeof(hdr));
    }

    struct curl_slist* resolve_list = mf_http_curl_apply_security(curl, resolve_entry, NULL, false);
    curl_easy_setopt(curl, CURLOPT_URL, url_buf);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request_json);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, mf_curl_bounded_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &chunk);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, (void*)c);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 4000L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, mcp_http_cancel_xfer_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, c);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

    CURLcode res = curl_easy_perform(curl);
    if (resolve_list) {
        curl_slist_free_all(resolve_list);
    }
    long resp_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp_code);
    c->last_http_status = (int)resp_code;
    if (out_http_code) {
        *out_http_code = (int)resp_code;
    }

    if (res != CURLE_OK) {
        curl_slist_free_all(headers);
        if (out_headers) {
            *out_headers = NULL;
        }
        if (res == CURLE_ABORTED_BY_CALLBACK ||
            (c->cancel_token && *(c->cancel_token)) ||
            mf_sse_async_current_is_closed()) {
            set_http_err(out_err, err_sz, "mcp_cancelled: MCP HTTP call cancelled");
        } else {
            set_http_err(out_err, err_sz, "http transport error: %s", curl_easy_strerror(res));
        }
        curl_easy_cleanup(curl);
        free(chunk.data);
        return NULL;
    }

    curl_easy_cleanup(curl);

    /* Handle SSE data frames ("data: {...}" lines): MCP streamable-HTTP may return text/event-stream */
    csilk_json_t* parsed = csilk_json_parse(chunk.data);
    if (!parsed) {
        parsed = parse_sse_jsonrpc_response(c, chunk.data, timeout_ms);
        if (!parsed) {
            free(chunk.data);
            curl_slist_free_all(headers);
            set_http_err(out_err, err_sz, "http response not valid JSON");
            return NULL;
        }
    }
    free(chunk.data);
    char* out = csilk_json_serialize(parsed, NULL);
    csilk_json_free(parsed);
    if (!out) {
        curl_slist_free_all(headers);
        set_http_err(out_err, err_sz, "oom");
        return NULL;
    }
    if (out_headers) {
        *out_headers = headers;
    } else {
        curl_slist_free_all(headers);
    }
    return out;
}
