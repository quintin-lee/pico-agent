#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "services/ai/tools/mcp/mcp_stdio_transport_priv.h"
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

void
mcp_stdio_set_err(char* out_err, size_t err_sz, const char* fmt, ...)
{
    if (!out_err || err_sz == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out_err, err_sz, fmt, ap);
    va_end(ap);
}

/* Write one frame to the stdio child and read back the response frame (newline-framed) */
bool
mcp_stdio_drain_stderr_nonblocking(mf_mcp_client_t* c)
{
    if (!c || c->err_fd < 0) {
        return false;
    }
    char    buf[512];
    ssize_t n;
    while ((n = read(c->err_fd, buf, sizeof(buf) - 1)) > 0) {
        buf[n] = '\0';
        size_t cur_len = strlen(c->last_error);
        if (cur_len + (size_t)n < sizeof(c->last_error) - 1) {
            strncat(c->last_error, buf, sizeof(c->last_error) - cur_len - 1);
        }
    }
    if (n == 0) {
        /* EOF reached on stderr: close descriptor to eliminate POLLHUP busy-loop */
        close(c->err_fd);
        c->err_fd = -1;
        return false;
    }
    return true;
}

int64_t
mf_mcp_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

bool
mcp_stdio_is_cancelled(const mf_mcp_client_t* c)
{
    return (c && c->cancel_token && *(c->cancel_token)) || mf_sse_async_current_is_closed();
}

int
mcp_stdio_write_all_cancel(int                    fd,
                           const char*            data,
                           size_t                 len,
                           int64_t                deadline_ms,
                           const mf_mcp_client_t* c,
                           char*                  out_err,
                           size_t                 err_sz)
{
    size_t off = 0;
    while (off < len) {
        if (mcp_stdio_is_cancelled(c)) {
            if (out_err && err_sz) {
                snprintf(out_err, err_sz, "mcp_cancelled: MCP stdio call cancelled");
            }
            return -1;
        }
        int64_t rem = deadline_ms - mf_mcp_monotonic_ms();
        if (rem <= 0) {
            if (out_err && err_sz) {
                snprintf(out_err, err_sz, "stdio write timed out");
            }
            return -1;
        }
        int           poll_ms = (rem > 50) ? 50 : (int)rem;
        struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
        int           prc = poll(&pfd, 1, poll_ms);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (out_err && err_sz) {
                snprintf(out_err, err_sz, "stdio write poll failed: %s", strerror(errno));
            }
            return -1;
        }
        if (prc == 0) {
            if (mf_mcp_monotonic_ms() >= deadline_ms) {
                if (out_err && err_sz) {
                    snprintf(out_err, err_sz, "stdio write timed out");
                }
                return -1;
            }
            continue;
        }
        if (pfd.revents & (POLLERR | POLLNVAL)) {
            if (out_err && err_sz) {
                snprintf(
                    out_err, err_sz, "stdio write failed: broken pipe (child process terminated)");
            }
            return -1;
        }
        size_t chunk = len - off;
        if (chunk > 4096) {
            chunk = 4096; /* <= PIPE_BUF so blocking pipe write never stalls after POLLOUT */
        }
        ssize_t w = write(fd, data + off, chunk);
        if (w < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            if (out_err && err_sz) {
                if (errno == EPIPE) {
                    snprintf(out_err,
                             err_sz,
                             "stdio write failed: broken pipe (child process terminated)");
                } else {
                    snprintf(out_err, err_sz, "stdio write failed: %s", strerror(errno));
                }
            }
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

int
mf_mcp_stdio_write_all(
    int fd, const char* data, size_t len, int64_t deadline_ms, char* out_err, size_t err_sz)
{
    return mcp_stdio_write_all_cancel(fd, data, len, deadline_ms, NULL, out_err, err_sz);
}

bool
mcp_stdio_is_jsonrpc_notification(const char* line)
{
    if (!line || !line[0]) {
        return false;
    }
    csilk_json_t* msg = csilk_json_parse(line);
    if (!msg) {
        return false;
    }
    bool is_notif = false;
    if (csilk_json_is_object(msg)) {
        bool has_method = (csilk_json_get(msg, "method") != NULL);
        const csilk_json_t* id_node = csilk_json_get(msg, "id");
        bool has_id = (id_node != NULL && !csilk_json_is_null(id_node));
        bool has_res = (csilk_json_get(msg, "result") != NULL || csilk_json_get(msg, "error") != NULL);
        if (has_method && !has_id && !has_res) {
            is_notif = true;
        }
    }
    csilk_json_free(msg);
    return is_notif;
}

bool
mcp_stdio_extract_req_id(const char* json_line, char* out_id, size_t cap)
{
    if (out_id && cap > 0) {
        out_id[0] = '\0';
    }
    if (!json_line || !out_id || cap < 2) {
        return false;
    }
    csilk_json_t* obj = csilk_json_parse(json_line);
    if (!obj || !csilk_json_is_object(obj)) {
        csilk_json_free(obj);
        return false;
    }
    const csilk_json_t* id_node = csilk_json_get(obj, "id");
    bool ok = false;
    if (id_node && !csilk_json_is_null(id_node)) {
        if (csilk_json_is_string(id_node)) {
            const char* s = csilk_json_string_value(id_node);
            if (s) {
                snprintf(out_id, cap, "s:%s", s);
                ok = true;
            }
        } else if (csilk_json_is_number(id_node)) {
            snprintf(out_id, cap, "n:%lld", (long long)csilk_json_as_int64(id_node, 0));
            ok = true;
        }
    }
    csilk_json_free(obj);
    return ok;
}

bool
mcp_stdio_handle_non_matching_frame(mf_mcp_client_t* c,
                                const char*      line,
                                const char*      expected_id,
                                int64_t          deadline_ms)
{
    if (!line || !line[0]) {
        return true; /* skip empty */
    }
    csilk_json_t* msg = csilk_json_parse(line);
    if (!msg || !csilk_json_is_object(msg)) {
        csilk_json_free(msg);
        return false;
    }
    bool                has_method = (csilk_json_get(msg, "method") != NULL);
    const csilk_json_t* id_node = csilk_json_get(msg, "id");
    bool                has_id = (id_node != NULL && !csilk_json_is_null(id_node));
    bool                has_res = (csilk_json_get(msg, "result") != NULL || csilk_json_get(msg, "error") != NULL);

    if (has_method && !has_res) {
        if (has_id) {
            const char* req_method = csilk_json_get_string(msg, "method");
            csilk_json_t* resp = csilk_json_object();
            csilk_json_add_string(resp, "jsonrpc", "2.0");
            csilk_json_add_object(resp, "id", csilk_json_copy((csilk_json_t*)id_node));
            if (req_method && strcmp(req_method, "elicitation/create") == 0) {
                const csilk_json_t* rparams = csilk_json_get(msg, "params");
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
                csilk_json_add_object(resp, "result", res_obj);
            } else {
                /* Unsupported server-initiated JSON-RPC request: reply -32601 so server does not hang */
                csilk_json_t* eobj = csilk_json_object();
                csilk_json_add_int(eobj, "code", -32601);
                csilk_json_add_string(eobj, "message", "Method not supported by client");
                csilk_json_add_object(resp, "error", eobj);
            }
            size_t elen = 0;
            char*  estr = csilk_json_serialize(resp, &elen);
            csilk_json_free(resp);
            if (estr && c->write_fd >= 0) {
                char* eframe = (char*)malloc(elen + 2);
                if (eframe) {
                    memcpy(eframe, estr, elen);
                    eframe[elen] = '\n';
                    eframe[elen + 1] = '\0';
                    char werr[128] = {0};
                    (void)mf_mcp_stdio_write_all(c->write_fd, eframe, elen + 1, deadline_ms, werr, sizeof(werr));
                    free(eframe);
                }
            }
            free(estr);
        }
        csilk_json_free(msg);
        return true; /* skipped notification or server request */
    }
    if (expected_id && expected_id[0] && has_res) {
        char got_id[128] = {0};
        if (has_id) {
            if (csilk_json_is_string(id_node)) {
                snprintf(got_id, sizeof(got_id), "s:%s", csilk_json_string_value(id_node));
            } else if (csilk_json_is_number(id_node)) {
                snprintf(got_id, sizeof(got_id), "n:%lld", (long long)csilk_json_as_int64(id_node, 0));
            }
        }
        if (strcmp(got_id, expected_id) != 0) {
            csilk_json_free(msg);
            return true; /* stale/mismatched response id */
        }
    }
    csilk_json_free(msg);
    return false;
}

int
mcp_stdio_pipe_cloexec(int fds[2])
{
#ifdef __linux__
    if (pipe2(fds, O_CLOEXEC) != 0) {
        return -1;
    }
#else
    if (pipe(fds) != 0) {
        return -1;
    }
    (void)fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(fds[1], F_SETFD, FD_CLOEXEC);
#endif
    return 0;
}

