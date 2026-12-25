#include "services/ai/coding/mcp/coding_local_mcp_oauth_priv.h"

#include <openssl/crypto.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static bool
extract_query_param(const char* query, const char* key, char* out, size_t cap)
{
    out[0] = '\0';
    size_t      klen = strlen(key);
    const char* p = query;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char* v = p + klen + 1;
            const char* amp = strchr(v, '&');
            size_t      len = amp ? (size_t)(amp - v) : strlen(v);
            if (len >= cap) {
                len = cap - 1;
            }
            memcpy(out, v, len);
            out[len] = '\0';
            return true;
        }
        p = strchr(p, '&');
        if (p) {
            p++;
        }
    }
    return false;
}

int
coding_local_mcp_oauth_await_login(coding_mcp_oauth_pending_t* pending,
                                   int                         timeout_sec,
                                   char*                       err_buf,
                                   size_t                      err_cap)
{
    if (!pending || pending->listen_fd < 0) {
        return -1;
    }
    if (timeout_sec <= 0) {
        timeout_sec = 120;
    }
    struct pollfd pfd = {.fd = pending->listen_fd, .events = POLLIN, .revents = 0};
    int           prc = poll(&pfd, 1, timeout_sec * 1000);
    if (prc <= 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "OAuth callback timed out");
        }
        return -1;
    }
    int cfd = accept(pending->listen_fd, NULL, NULL);
    if (cfd < 0) {
        return -1;
    }
    char    req[4096];
    ssize_t n = read(cfd, req, sizeof(req) - 1);
    if (n <= 0) {
        close(cfd);
        return -1;
    }
    req[n] = '\0';
    char* sp1 = strchr(req, ' ');
    char* sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
    if (!sp1 || !sp2) {
        close(cfd);
        return -1;
    }
    *sp2 = '\0';
    char* qmark = strchr(sp1 + 1, '?');
    if (!qmark) {
        close(cfd);
        return -1;
    }
    char code[512] = {0}, state[128] = {0};
    extract_query_param(qmark + 1, "code", code, sizeof(code));
    extract_query_param(qmark + 1, "state", state, sizeof(state));

    bool        ok_state = (state[0] && strcmp(state, pending->state) == 0 && code[0]);
    const char* http_reply = ok_state
        ? "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
          "<html><body><h3>Authorization complete. You may close this window.</h3></body></html>"
        : "HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n"
          "Invalid OAuth callback state or missing code.";
    ssize_t     hw = write(cfd, http_reply, strlen(http_reply));
    (void)hw;
    close(cfd);

    if (!ok_state) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "OAuth callback state mismatch or missing code");
        }
        return -1;
    }

    char ecid[256], ecsec[256], eredir[512], ecode[512], ever[256];
    coding_lmcp_oauth_priv_url_encode(pending->client_id, ecid, sizeof(ecid));
    coding_lmcp_oauth_priv_url_encode(pending->client_secret, ecsec, sizeof(ecsec));
    coding_lmcp_oauth_priv_url_encode(pending->redirect_uri, eredir, sizeof(eredir));
    coding_lmcp_oauth_priv_url_encode(code, ecode, sizeof(ecode));
    coding_lmcp_oauth_priv_url_encode(pending->code_verifier, ever, sizeof(ever));

    char body[2048];
    if (ecsec[0]) {
        snprintf(body,
                 sizeof(body),
                 "grant_type=authorization_code&code=%s&redirect_uri=%s&client_id=%s&client_secret=%s&code_verifier=%s",
                 ecode,
                 eredir,
                 ecid,
                 ecsec,
                 ever);
    } else {
        snprintf(body,
                 sizeof(body),
                 "grant_type=authorization_code&code=%s&redirect_uri=%s&client_id=%s&code_verifier=%s",
                 ecode,
                 eredir,
                 ecid,
                 ever);
    }
    long  tcode = 0;
    char* raw = coding_lmcp_oauth_priv_http_req(
        pending->token_endpoint, body, "application/x-www-form-urlencoded", &tcode);
    OPENSSL_cleanse(body, sizeof(body));
    if (!raw || tcode < 200 || tcode >= 300) {
        if (raw) {
            OPENSSL_cleanse(raw, strlen(raw));
            free(raw);
        }
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "OAuth token exchange failed (HTTP %ld)", tcode);
        }
        return -1;
    }
    csilk_json_t* tok_obj = csilk_json_parse(raw);
    OPENSSL_cleanse(raw, strlen(raw));
    free(raw);
    const char* at = tok_obj ? csilk_json_get_string(tok_obj, "access_token") : NULL;
    if (!at || !at[0]) {
        csilk_json_free(tok_obj);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "OAuth token response missing access_token");
        }
        return -1;
    }

    int64_t       now = (int64_t)time(NULL);
    int64_t       ei = csilk_json_as_int64(csilk_json_get(tok_obj, "expires_in"), 3600);
    const char*   rt = csilk_json_get_string(tok_obj, "refresh_token");
    const char*   tt = csilk_json_get_string(tok_obj, "token_type");
    const char*   sc = csilk_json_get_string(tok_obj, "scope");
    csilk_json_t* entry = csilk_json_object();
    csilk_json_add_string(entry, "access_token", at);
    if (rt && rt[0]) {
        csilk_json_add_string(entry, "refresh_token", rt);
    }
    csilk_json_add_string(entry, "token_type", (tt && tt[0]) ? tt : "Bearer");
    csilk_json_add_int(entry, "expires_at", now + ei);
    if (sc && sc[0]) {
        csilk_json_add_string(entry, "scope", sc);
    }
    csilk_json_add_string(entry, "client_id", pending->client_id);
    if (pending->client_secret[0]) {
        csilk_json_add_string(entry, "client_secret", pending->client_secret);
    }
    csilk_json_add_string(entry, "authorization_endpoint", pending->auth_endpoint);
    csilk_json_add_string(entry, "token_endpoint", pending->token_endpoint);
    csilk_json_add_string(entry, "resource_url", pending->resource_url);
    int rc = coding_lmcp_oauth_priv_save_token_entry(pending->server_name, entry);
    csilk_json_free(entry);
    csilk_json_free(tok_obj);
    return rc;
}

void
coding_local_mcp_oauth_pending_free(coding_mcp_oauth_pending_t* pending)
{
    if (!pending) {
        return;
    }
    if (pending->listen_fd >= 0) {
        close(pending->listen_fd);
    }
    OPENSSL_cleanse(pending->client_secret, sizeof(pending->client_secret));
    OPENSSL_cleanse(pending->code_verifier, sizeof(pending->code_verifier));
    free(pending);
}
