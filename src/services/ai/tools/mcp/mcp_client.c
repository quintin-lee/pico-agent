#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "services/ai/tools/mcp/mcp_client_priv.h"
#include <openssl/crypto.h>
#include <errno.h>
#include <signal.h>
#include <sys/wait.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static atomic_llong s_mcp_req_id = 1;

/* Construct a JSON-RPC 2.0 request frame {jsonrpc, id, method, params}, returning a heap-allocated JSON string */
char*
mf_mcp_client_priv_build_request(const char* method, const csilk_json_t* params)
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

    char* req = mf_mcp_client_priv_build_request("initialize", params);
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
