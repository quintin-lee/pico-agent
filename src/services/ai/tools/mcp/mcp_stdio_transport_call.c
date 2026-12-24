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
char*
mf_mcp_stdio_call(mf_mcp_client_t* c, const char* request_json, char* out_err, size_t err_sz)
{
    const mf_mcp_server_t* s = c->server;
    if (c->read_fd < 0 || c->write_fd < 0) {
        /* First call: spawn the child process */
        size_t argc = 0;
        char** argv = mcp_stdio_build_argv(s, &argc);
        if (!argv) {
            mcp_stdio_set_err(out_err, err_sz, "stdio argv build failed");
            return NULL;
        }
        size_t envc = 0;
        size_t env_basec = 0;
        char** envp = mcp_stdio_build_envp(s, &envc, &env_basec);

        int in_pipe[2] = {-1, -1};
        int out_pipe[2] = {-1, -1};
        int err_pipe[2] = {-1, -1};
        if (mcp_stdio_pipe_cloexec(in_pipe) != 0 || mcp_stdio_pipe_cloexec(out_pipe) != 0 ||
            mcp_stdio_pipe_cloexec(err_pipe) != 0) {
            if (in_pipe[0] >= 0) {
                close(in_pipe[0]);
                close(in_pipe[1]);
            }
            if (out_pipe[0] >= 0) {
                close(out_pipe[0]);
                close(out_pipe[1]);
            }
            if (err_pipe[0] >= 0) {
                close(err_pipe[0]);
                close(err_pipe[1]);
            }
            for (size_t i = 0; i < argc; i++) {
                free(argv[i]);
            }
            free(argv);
            if (envp) {
                mcp_stdio_free_envp(envp, env_basec, envc);
            }
            mcp_stdio_set_err(out_err, err_sz, "pipe() failed: %s", strerror(errno));
            return NULL;
        }
        fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(in_pipe[1], F_SETFL, O_NONBLOCK);
        fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);

        /* Read env vars and parse numbers before fork() so the fork-exec child only executes async-signal-safe calls */
        struct rlimit rl_fsize = {64ULL * 1024ULL * 1024ULL, 64ULL * 1024ULL * 1024ULL};
        const char*   fsize_mb_str = getenv("PICO_AGENT_MCP_RLIMIT_FSIZE_MB");
        if (fsize_mb_str && fsize_mb_str[0]) {
            long fsize_mb = strtol(fsize_mb_str, NULL, 10);
            if (fsize_mb > 0 && fsize_mb <= 16384) {
                rlim_t fbytes = (rlim_t)fsize_mb * 1024ULL * 1024ULL;
                rl_fsize.rlim_cur = fbytes;
                rl_fsize.rlim_max = fbytes;
            }
        }

        bool          apply_as_limit = false;
        struct rlimit rl_as = {0, 0};
        const char*   as_mb_str = getenv("PICO_AGENT_MCP_RLIMIT_AS_MB");
        if (as_mb_str && as_mb_str[0]) {
            long as_mb = strtol(as_mb_str, NULL, 10);
            if (as_mb > 0 && as_mb <= 65536) {
                rlim_t bytes = (rlim_t)as_mb * 1024ULL * 1024ULL;
                rl_as.rlim_cur = bytes;
                rl_as.rlim_max = bytes;
                apply_as_limit = true;
            }
        }

        pid_t pid = fork();
        if (pid < 0) {
            close(in_pipe[0]);
            close(in_pipe[1]);
            close(out_pipe[0]);
            close(out_pipe[1]);
            close(err_pipe[0]);
            close(err_pipe[1]);
            for (size_t i = 0; i < argc; i++) {
                free(argv[i]);
            }
            free(argv);
            if (envp) {
                mcp_stdio_free_envp(envp, env_basec, envc);
            }
            mcp_stdio_set_err(out_err, err_sz, "fork failed: %s", strerror(errno));
            return NULL;
        }
        if (pid == 0) {
            /* Child branch:
               0. Separate process group and resource limit isolation (defense in depth, avoids core dumps/leaks or stray grandchildren) */
            (void)setpgid(0, 0);

            struct rlimit rl_core = {0, 0};
            (void)setrlimit(RLIMIT_CORE, &rl_core);

            struct rlimit rl_nofile;
            if (getrlimit(RLIMIT_NOFILE, &rl_nofile) == 0 && rl_nofile.rlim_cur > 1024) {
                rl_nofile.rlim_cur = 1024;
                if (rl_nofile.rlim_max > 1024) {
                    rl_nofile.rlim_max = 1024;
                }
                (void)setrlimit(RLIMIT_NOFILE, &rl_nofile);
            }

            (void)setrlimit(RLIMIT_FSIZE, &rl_fsize);
            if (apply_as_limit) {
                (void)setrlimit(RLIMIT_AS, &rl_as);
            }

            /* 1. First redirect standard input/output/error descriptors */
            if (dup2(in_pipe[0], STDIN_FILENO) < 0 || dup2(out_pipe[1], STDOUT_FILENO) < 0 ||
                dup2(err_pipe[1], STDERR_FILENO) < 0) {
                _exit(127);
            }
            /* 2. Close original pipe ends */
            close(in_pipe[0]);
            close(in_pipe[1]);
            close(out_pipe[0]);
            close(out_pipe[1]);
            close(err_pipe[0]);
            close(err_pipe[1]);

            /* 3. Close all inherited descriptors > 2 for strict isolation */
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
            closefrom(3);
#else
            int max_fd = (int)sysconf(_SC_OPEN_MAX);
            if (max_fd < 0 || max_fd > 4096) {
                max_fd = 4096;
            }
            for (int fd = 3; fd < max_fd; fd++) {
                close(fd);
            }
#endif
            static char* const safe_fallback_env[] = {
                "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                "TERM=dumb",
                NULL};
            (void)signal(SIGPIPE, SIG_DFL);
            execve(argv[0], argv, envp ? (char* const*)envp : safe_fallback_env);
            _exit(127);
        }
        (void)setpgid(pid, pid);
        c->child_pid = pid;
        c->read_fd = out_pipe[0]; /* Parent reads child stdout */
        c->write_fd = in_pipe[1]; /* Parent writes child stdin */
        c->err_fd = err_pipe[0];  /* Parent reads child stderr */
        close(in_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[1]);
        for (size_t i = 0; i < argc; i++) {
            free(argv[i]);
        }
        free(argv);
        if (envp) {
            mcp_stdio_free_envp(envp, env_basec, envc);
        }

        /* Timeout is backed by the caller layer (http/curl CURL timeout + bridge overall budget);
           pipe fds are ordinary file descriptors, not sockets, so SO_RCVTIMEO cannot be set. */
    }

    int     timeout_ms = (c->server && c->server->timeout_ms > 0) ? c->server->timeout_ms : 30000;
    int64_t deadline_ms = mf_mcp_monotonic_ms() + (int64_t)timeout_ms;
    char    expected_id[128] = {0};
    (void)mcp_stdio_extract_req_id(request_json, expected_id, sizeof(expected_id));

    /* Write the request frame (with newline), using a precomputed length and monotonic clock budget */
    size_t req_len = strlen(request_json);
    size_t frame_len = req_len + 1;
    char*  frame = malloc(frame_len + 1);
    if (!frame) {
        mcp_stdio_set_err(out_err, err_sz, "oom");
        return NULL;
    }
    memcpy(frame, request_json, req_len);
    frame[req_len] = '\n';
    frame[frame_len] = '\0';
    if (mcp_stdio_write_all_cancel(c->write_fd, frame, frame_len, deadline_ms, c, out_err, err_sz) != 0) {
        free(frame);
        return NULL;
    }
    free(frame);

    /* Read the response frame (4KB block-buffered reads, memchr fast scan for framing, dual-FD poll + monotonic deadline) */
    c->last_error[0] = '\0';
    char* resp = (char*)malloc(MCP_MAX_FRAME_SIZE + MCP_IO_BUFFER_SIZE + 1);
    if (!resp) {
        mcp_stdio_set_err(out_err, err_sz, "oom allocating stdio response buffer");
        return NULL;
    }
    size_t n = 0;

    while (n < MCP_MAX_FRAME_SIZE) {
        /* 1. If the buffer has unconsumed data, scan it in memory for a newline */
        if (c->framer.head < c->framer.tail) {
            char* p = (char*)memchr(
                c->framer.buf + c->framer.head, '\n', c->framer.tail - c->framer.head);
            if (p) {
                size_t len = (size_t)(p - (c->framer.buf + c->framer.head));
                memcpy(resp + n, c->framer.buf + c->framer.head, len);
                n += len;
                c->framer.head = (size_t)(p - c->framer.buf) + 1;
                resp[n] = '\0';
                /* Skip notifications, reply -32601 to unsupported server requests, and match response id */
                while (n > 0 && (resp[n - 1] == '\n' || resp[n - 1] == '\r')) {
                    resp[--n] = '\0';
                }
                if (mcp_stdio_handle_non_matching_frame(c, resp, expected_id, deadline_ms)) {
                    n = 0;
                    resp[0] = '\0';
                    continue;
                }
                return resp;
            } else {
                /* No newline in buffer, move all of it into resp */
                size_t len = c->framer.tail - c->framer.head;
                memcpy(resp + n, c->framer.buf + c->framer.head, len);
                n += len;
                c->framer.head = c->framer.tail = 0;
            }
        }

        /* 2. Buffer empty, perform dual-way poll and block read */
        if (c->framer.head == c->framer.tail) {
            if (mcp_stdio_is_cancelled(c)) {
                mcp_stdio_set_err(out_err, err_sz, "mcp_cancelled: MCP stdio call cancelled");
                c->framer.head = c->framer.tail = 0;
                free(resp);
                return NULL;
            }
            c->framer.head = c->framer.tail = 0;
            int64_t rem = deadline_ms - mf_mcp_monotonic_ms();
            if (rem <= 0) {
                goto read_timeout;
            }
            int           remaining_ms = (rem > 50) ? 50 : (int)rem;
            struct pollfd pfds[2] = {
                {.fd = c->read_fd, .events = POLLIN, .revents = 0},
                {.fd = c->err_fd,  .events = POLLIN, .revents = 0}
            };
            int nfds = (c->err_fd >= 0) ? 2 : 1;
            int prc = poll(pfds, nfds, remaining_ms);
            if (prc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                mcp_stdio_set_err(out_err, err_sz, "stdio poll failed: %s", strerror(errno));
                c->framer.head = c->framer.tail = 0;
                free(resp);
                return NULL;
            }
            if (prc == 0) {
                if (mf_mcp_monotonic_ms() < deadline_ms) {
                    continue;
                }
            read_timeout:
                mcp_stdio_drain_stderr_nonblocking(c);
                if (c->last_error[0] != '\0') {
                    /* Explicit precision truncation: last_error(1024B) may exceed the caller's 256B out_err,
                       keep the first 100 bytes to accommodate prefix text and trailing NUL, eliminating -Wformat-truncation */
                    mcp_stdio_set_err(out_err,
                                  err_sz,
                                  "stdio read timed out after %d ms. %.100s",
                                  timeout_ms,
                                  c->last_error);
                } else {
                    mcp_stdio_set_err(
                        out_err, err_sz, "stdio read timed out after %d ms", timeout_ms);
                }
                c->framer.head = c->framer.tail = 0;
                free(resp);
                return NULL;
            }
            if (c->err_fd >= 0 && (pfds[1].revents & POLLNVAL)) {
                close(c->err_fd);
                c->err_fd = -1;
            } else if (c->err_fd >= 0 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
                mcp_stdio_drain_stderr_nonblocking(c);
            }
            if (pfds[0].revents & POLLNVAL) {
                mcp_stdio_set_err(out_err, err_sz, "stdio read failed: descriptor invalid (POLLNVAL)");
                c->framer.head = c->framer.tail = 0;
                free(resp);
                return NULL;
            }
            if ((pfds[0].revents & POLLERR) && !(pfds[0].revents & POLLIN)) {
                mcp_stdio_drain_stderr_nonblocking(c);
                mcp_stdio_set_err(out_err, err_sz, "stdio read failed: pipe error");
                c->framer.head = c->framer.tail = 0;
                free(resp);
                return NULL;
            }
            if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t r = read(c->read_fd, c->framer.buf, MCP_IO_BUFFER_SIZE);
                if (r == 0) {
                    /* EOF */
                    mcp_stdio_drain_stderr_nonblocking(c);
                    if (n > 0) {
                        resp[n] = '\0';
                        while (n > 0 && (resp[n - 1] == '\n' || resp[n - 1] == '\r')) {
                            resp[--n] = '\0';
                        }
                        if (!mcp_stdio_is_jsonrpc_notification(resp) &&
                            !mcp_stdio_handle_non_matching_frame(c, resp, expected_id, deadline_ms)) {
                            return resp;
                        }
                    }
                    if (c->last_error[0] != '\0') {
                        /* Explicit precision truncation: last_error(1024B) may exceed the caller's 256B out_err,
                           keep at most 250 bytes to accommodate trailing NUL, eliminating -Wformat-truncation */
                        mcp_stdio_set_err(out_err, err_sz, "%.250s", c->last_error);
                    } else {
                        mcp_stdio_set_err(out_err, err_sz, "stdio child produced no response");
                    }
                    c->framer.head = c->framer.tail = 0;
                    free(resp);
                    return NULL;
                }
                if (r < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                        continue;
                    }
                    mcp_stdio_set_err(out_err, err_sz, "stdio read failed: %s", strerror(errno));
                    c->framer.head = c->framer.tail = 0;
                    free(resp);
                    return NULL;
                }
                c->framer.tail = (size_t)r;
            }
        }
    }

    /* Exceeds the 1MB threshold */
    c->framer.head = c->framer.tail = 0;
    mcp_stdio_set_err(out_err, err_sz, "stdio response frame exceeded 1MB limit");
    free(resp);
    return NULL;
}
