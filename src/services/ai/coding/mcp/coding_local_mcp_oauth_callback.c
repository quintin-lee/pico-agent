#include "services/ai/coding/mcp/coding_local_mcp_oauth_priv.h"

#include <errno.h>
#include <openssl/crypto.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static void
url_decode_in_place(char* s)
{
    if (!s) {
        return;
    }
    char* r = s;
    char* w = s;
    while (*r) {
        if (*r == '%' && r[1] && r[2]) {
            char hex[3] = {r[1], r[2], '\0'};
            char* endp = NULL;
            long  v = strtol(hex, &endp, 16);
            if (endp == hex + 2) {
                *w++ = (char)v;
                r += 3;
                continue;
            }
        } else if (*r == '+') {
            *w++ = ' ';
            r++;
            continue;
        }
        *w++ = *r++;
    }
    *w = '\0';
}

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
coding_local_mcp_oauth_await_login_cancel(coding_mcp_oauth_pending_t* pending,
                                          int                         timeout_sec,
                                          const volatile bool*        cancel_token,
                                          char*                       err_buf,
                                          size_t                      err_cap)
{
    if (!pending || pending->listen_fd < 0) {
        return -1;
    }
    if (timeout_sec <= 0) {
        timeout_sec = 120;
    }
    struct timespec start_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);
    int64_t deadline_ms =
        (int64_t)start_ts.tv_sec * 1000LL + start_ts.tv_nsec / 1000000LL + (int64_t)timeout_sec * 1000LL;
    char code[512] = {0}, state[128] = {0}, oauth_err[128] = {0};
    for (;;) {
        if (cancel_token && *cancel_token) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "OAuth login cancelled");
            }
            return -1;
        }
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        int64_t now_ms = (int64_t)now_ts.tv_sec * 1000LL + now_ts.tv_nsec / 1000000LL;
        if (now_ms >= deadline_ms) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "OAuth callback timed out");
            }
            return -1;
        }
        int           rem = (int)(deadline_ms - now_ms);
        int           slice = rem > 200 ? 200 : rem;
        struct pollfd pfd = {.fd = pending->listen_fd, .events = POLLIN, .revents = 0};
        int           prc = poll(&pfd, 1, slice);
        if (prc == 0) {
            continue;
        }
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        int cfd = accept(pending->listen_fd, NULL, NULL);
        if (cfd < 0) {
            continue;
        }
        struct timeval rtv = {.tv_sec = 5, .tv_usec = 0};
        (void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
        char    req[4096];
        ssize_t n = read(cfd, req, sizeof(req) - 1);
        if (n <= 0) {
            close(cfd);
            continue;
        }
        req[n] = '\0';
        char* sp1 = strchr(req, ' ');
        char* sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
        if (!sp1 || !sp2) {
            close(cfd);
            continue;
        }
        *sp2 = '\0';
        char* qmark = strchr(sp1 + 1, '?');
        if (!qmark) {
            const char* not_found =
                "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            ssize_t nw = write(cfd, not_found, strlen(not_found));
            (void)nw;
            close(cfd);
            continue;
        }
        code[0] = '\0';
        state[0] = '\0';
        oauth_err[0] = '\0';
        extract_query_param(qmark + 1, "code", code, sizeof(code));
        extract_query_param(qmark + 1, "state", state, sizeof(state));
        extract_query_param(qmark + 1, "error", oauth_err, sizeof(oauth_err));
        if (!code[0] && !oauth_err[0]) {
            const char* not_found =
                "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            ssize_t nw = write(cfd, not_found, strlen(not_found));
            (void)nw;
            close(cfd);
            continue;
        }
        url_decode_in_place(code);
        url_decode_in_place(state);

        bool        ok_state = (state[0] && strcmp(state, pending->state) == 0 && code[0] && !oauth_err[0]);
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
        break;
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

int
coding_local_mcp_oauth_await_login(coding_mcp_oauth_pending_t* pending,
                                   int                         timeout_sec,
                                   char*                       err_buf,
                                   size_t                      err_cap)
{
    return coding_local_mcp_oauth_await_login_cancel(pending, timeout_sec, NULL, err_buf, err_cap);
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
