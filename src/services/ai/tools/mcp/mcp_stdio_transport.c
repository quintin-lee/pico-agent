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

extern char** environ;

static void
set_stdio_err(char* out_err, size_t err_sz, const char* fmt, ...)
{
    if (!out_err || err_sz == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out_err, err_sz, fmt, ap);
    va_end(ap);
}

/* PATH lookup: resolve a bare command name (no '/') to an absolute executable path. 0 on success / 1 if not found */
static int
resolve_exec_on_path(const char* prog, char* out, size_t out_sz)
{
    const char* path = getenv("PATH");
    if (!path) {
        path = "/usr/local/bin:/usr/bin:/bin";
    }
    char path_copy[1024];
    snprintf(path_copy, sizeof(path_copy), "%s", path);
    char* saveptr = NULL;
    for (char* tok = strtok_r(path_copy, ":", &saveptr); tok; tok = strtok_r(NULL, ":", &saveptr)) {
        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", tok, prog);
        if (access(full, X_OK) == 0) {
            if (strlen(full) >= out_sz) {
                continue;
            }
            snprintf(out, out_sz, "%s", full);
            return 0;
        }
    }
    return 1;
}

/* Parse command + args_json -> NULL-terminated argv array */
static char**
build_argv(const mf_mcp_server_t* s, size_t* out_argc)
{
    /* command is like "node /path/script.js" (contains spaces, no shell metacharacters, validated by rules).
     * Tokenize by whitespace: argv[0] = executable, rest are args; then append args_json.
     * execve does no PATH lookup, so argv[0] must be an absolute path (resolve_exec). */
    char* stack_argv[64];
    int   argc = 0;
    char  cmd_copy[512];
    snprintf(cmd_copy, sizeof(cmd_copy), "%s", s->command);

    bool  truncated = false;
    char* saveptr = NULL;
    char* tok = strtok_r(cmd_copy, " \t", &saveptr);
    while (tok) {
        if (argc >= 40) {
            truncated = true;
            break;
        }
        stack_argv[argc++] = strdup(tok);
        if (!stack_argv[argc - 1]) {
            for (int k = 0; k < argc; k++) {
                free(stack_argv[k]);
            }
            return NULL;
        }
        tok = strtok_r(NULL, " \t", &saveptr);
    }
    if (argc == 0) {
        return NULL;
    }

    if (s->args_json[0]) {
        csilk_json_t* arr = csilk_json_parse(s->args_json);
        if (arr && csilk_json_is_array(arr)) {
            size_t n = csilk_json_array_size(arr);
            for (size_t i = 0; i < n; i++) {
                if (argc >= 40) {
                    truncated = true;
                    break;
                }
                const csilk_json_t* item = csilk_json_array_get(arr, i);
                if (item && csilk_json_is_string(item)) {
                    stack_argv[argc++] = strdup(csilk_json_string_value(item));
                    if (!stack_argv[argc - 1]) {
                        for (int k = 0; k < argc; k++) {
                            free(stack_argv[k]);
                        }
                        csilk_json_free(arr);
                        return NULL;
                    }
                }
            }
        }
        if (arr) {
            csilk_json_free(arr);
        }
    }
    stack_argv[argc] = NULL;

    if (truncated) {
        CSILK_LOG_W("MCP server '%s' command/args truncated to 40 arguments limit",
                    s->name[0] ? s->name : "unknown");
    }

    /* execve does no PATH lookup on argv[0], must resolve to an absolute path or ENOENT.
       Only use PATH resolution when argv[0] contains no '/' (bare command name). */
    if (argc > 0 && strchr(stack_argv[0], '/') == NULL) {
        char resolved[512];
        if (resolve_exec_on_path(stack_argv[0], resolved, sizeof(resolved)) == 0) {
            free(stack_argv[0]);
            stack_argv[0] = strdup(resolved);
            if (!stack_argv[0]) {
                for (int k = 0; k < argc; k++) {
                    free(stack_argv[k]);
                }
                return NULL;
            }
        }
    }

    /* Script files (.sh/.js/.py) directly execve via kernel shebang; after stdin dup2, bash's
       internal read reports "Bad file descriptor" and cannot read the response; must explicitly invoke
       with an interpreter prefix. On match, insert the interpreter at argv[0] and shift original argv[0]
       to argv[1] (only STDIO transport carries scripts; HTTP transport does not use the argv array,
       so this check has no side effects). */
    if (argc > 0) {
        const char* exec0 = stack_argv[0];
        size_t      ln = strlen(exec0);
        const char* interp = NULL;
        if (ln >= 3 && strcmp(exec0 + ln - 3, ".sh") == 0) {
            interp = "bash";
        } else if (ln >= 3 && strcmp(exec0 + ln - 3, ".js") == 0) {
            interp = "node";
        } else if (ln >= 3 && strcmp(exec0 + ln - 3, ".py") == 0) {
            interp = "python3";
        }
        if (interp) {
            /* execve does no PATH lookup; the interpreter must resolve to an absolute path or ENOENT. */
            char resolved[512];
            if (strchr(interp, '/') == NULL &&
                resolve_exec_on_path(interp, resolved, sizeof(resolved)) == 0) {
                interp = resolved;
            }
            char** shifted = malloc((argc + 2) * sizeof(char*));
            if (!shifted) {
                for (int i = 0; i < argc; i++) {
                    free(stack_argv[i]);
                }
                return NULL;
            }
            shifted[0] = strdup(interp);
            if (!shifted[0]) {
                free(shifted);
                for (int i = 0; i < argc; i++) {
                    free(stack_argv[i]);
                }
                return NULL;
            }
            for (int k = 0; k < argc; k++) {
                shifted[k + 1] = stack_argv[k];
            }
            shifted[argc + 1] = NULL;
            /* The interpreter must be argv[0] (execve target), original argv shifted to 1..argc.
               shifted already arranged [interp, orig0, ...]; copy back into stack_argv;
               heap-string ownership transfers to the result array and is freed uniformly at the end. */
            for (int k = 0; k < argc + 2; k++) {
                stack_argv[k] = shifted[k];
            }
            argc++;
            stack_argv[argc] = NULL;
            free(shifted);
        }
    }

    char** result = malloc((argc + 1) * sizeof(char*));
    if (!result) {
        for (int i = 0; i < argc; i++) {
            free(stack_argv[i]);
        }
        return NULL;
    }
    for (int i = 0; i <= argc; i++) {
        result[i] = stack_argv[i];
    }
    *out_argc = argc;
    return result;
}

/* Build a restricted redacted envp (filter sensitive keys, append custom KEY=VALUE validated against allow/deny lists when env_json non-empty) */
static char**
build_envp(const mf_mcp_server_t* s, size_t* out_envc, size_t* out_basec)
{
    size_t env_total = 0;
    for (char** p = environ; *p; p++) {
        env_total++;
    }

    char** envp = malloc((env_total + 64 + 1) * sizeof(char*));
    if (!envp) {
        *out_envc = 0;
        if (out_basec) {
            *out_basec = 0;
        }
        return NULL;
    }

    size_t idx = 0;
    bool   has_npm_cache = false;
    for (char** p = environ; *p; p++) {
        if (!mf_mcp_is_sensitive_env(*p)) {
            if (strncmp(*p, "npm_config_cache=", 17) == 0 ||
                strncmp(*p, "NPM_CONFIG_CACHE=", 17) == 0) {
                has_npm_cache = true;
            }
            envp[idx++] = *p;
        }
    }
    if (!has_npm_cache) {
        /* Automatically inject a safe writable npm cache directory to prevent npx EACCES in containers without /home */
        if (access("/app/data", W_OK) == 0) {
            envp[idx++] = "npm_config_cache=/app/data/.npm";
        } else {
            envp[idx++] = "npm_config_cache=/tmp/.npm";
        }
    }
    size_t base_c = idx;
    if (out_basec) {
        *out_basec = base_c;
    }

    if (s && s->env_json[0]) {
        csilk_json_t* obj = csilk_json_parse(s->env_json);
        if (obj && csilk_json_is_object(obj)) {
            size_t obj_n = csilk_json_object_size(obj);
            for (size_t i = 0; i < obj_n && idx < env_total + 64; i++) {
                const char*         key = csilk_json_object_key(obj, i);
                const csilk_json_t* val = csilk_json_object_val(obj, i);
                if (key && val && csilk_json_is_string(val)) {
                    const char* val_str = csilk_json_string_value(val);
                    if (mf_mcp_env_key_is_blocked(key)) {
                        CSILK_LOG_W("mcp_client: blocked dangerous env_json key '%s'", key);
                        continue;
                    }
                    if (!val_str || strpbrk(val_str, "\r\n") != NULL) {
                        CSILK_LOG_W(
                            "mcp_client: blocked env_json key '%s' due to control characters", key);
                        continue;
                    }
                    char buf[512];
                    snprintf(buf, sizeof(buf), "%s=%s", key, val_str);
                    envp[idx++] = strdup(buf);
                }
            }
        }
        if (obj) {
            csilk_json_free(obj);
        }
    }

    envp[idx] = NULL;
    *out_envc = idx;
    return envp;
}

/* Free the malloc array returned by build_envp and custom-allocated strings */
static void
free_envp(char** envp, size_t base_count, size_t total_count)
{
    if (!envp) {
        return;
    }
    for (size_t i = base_count; i < total_count; i++) {
        free(envp[i]);
    }
    free(envp);
}

/* Write one frame to the stdio child and read back the response frame (newline-framed) */
static bool
drain_stderr_nonblocking(mf_mcp_client_t* c)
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

static bool
mcp_stdio_is_cancelled(const mf_mcp_client_t* c)
{
    return (c && c->cancel_token && *(c->cancel_token)) || mf_sse_async_current_is_closed();
}

static int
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

static bool
stdio_is_jsonrpc_notification(const char* line)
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

static bool
stdio_extract_req_id(const char* json_line, char* out_id, size_t cap)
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

static bool
stdio_handle_non_matching_frame(mf_mcp_client_t* c,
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

static int
stdio_pipe_cloexec(int fds[2])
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

char*
mf_mcp_stdio_call(mf_mcp_client_t* c, const char* request_json, char* out_err, size_t err_sz)
{
    const mf_mcp_server_t* s = c->server;
    if (c->read_fd < 0 || c->write_fd < 0) {
        /* First call: spawn the child process */
        size_t argc = 0;
        char** argv = build_argv(s, &argc);
        if (!argv) {
            set_stdio_err(out_err, err_sz, "stdio argv build failed");
            return NULL;
        }
        size_t envc = 0;
        size_t env_basec = 0;
        char** envp = build_envp(s, &envc, &env_basec);

        int in_pipe[2] = {-1, -1};
        int out_pipe[2] = {-1, -1};
        int err_pipe[2] = {-1, -1};
        if (stdio_pipe_cloexec(in_pipe) != 0 || stdio_pipe_cloexec(out_pipe) != 0 ||
            stdio_pipe_cloexec(err_pipe) != 0) {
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
                free_envp(envp, env_basec, envc);
            }
            set_stdio_err(out_err, err_sz, "pipe() failed: %s", strerror(errno));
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
                free_envp(envp, env_basec, envc);
            }
            set_stdio_err(out_err, err_sz, "fork failed: %s", strerror(errno));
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
            free_envp(envp, env_basec, envc);
        }

        /* Timeout is backed by the caller layer (http/curl CURL timeout + bridge overall budget);
           pipe fds are ordinary file descriptors, not sockets, so SO_RCVTIMEO cannot be set. */
    }

    int     timeout_ms = (c->server && c->server->timeout_ms > 0) ? c->server->timeout_ms : 30000;
    int64_t deadline_ms = mf_mcp_monotonic_ms() + (int64_t)timeout_ms;
    char    expected_id[128] = {0};
    (void)stdio_extract_req_id(request_json, expected_id, sizeof(expected_id));

    /* Write the request frame (with newline), using a precomputed length and monotonic clock budget */
    size_t req_len = strlen(request_json);
    size_t frame_len = req_len + 1;
    char*  frame = malloc(frame_len + 1);
    if (!frame) {
        set_stdio_err(out_err, err_sz, "oom");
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
        set_stdio_err(out_err, err_sz, "oom allocating stdio response buffer");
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
                if (stdio_handle_non_matching_frame(c, resp, expected_id, deadline_ms)) {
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
                set_stdio_err(out_err, err_sz, "mcp_cancelled: MCP stdio call cancelled");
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
                set_stdio_err(out_err, err_sz, "stdio poll failed: %s", strerror(errno));
                c->framer.head = c->framer.tail = 0;
                free(resp);
                return NULL;
            }
            if (prc == 0) {
                if (mf_mcp_monotonic_ms() < deadline_ms) {
                    continue;
                }
            read_timeout:
                drain_stderr_nonblocking(c);
                if (c->last_error[0] != '\0') {
                    /* Explicit precision truncation: last_error(1024B) may exceed the caller's 256B out_err,
                       keep the first 100 bytes to accommodate prefix text and trailing NUL, eliminating -Wformat-truncation */
                    set_stdio_err(out_err,
                                  err_sz,
                                  "stdio read timed out after %d ms. %.100s",
                                  timeout_ms,
                                  c->last_error);
                } else {
                    set_stdio_err(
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
                drain_stderr_nonblocking(c);
            }
            if (pfds[0].revents & POLLNVAL) {
                set_stdio_err(out_err, err_sz, "stdio read failed: descriptor invalid (POLLNVAL)");
                c->framer.head = c->framer.tail = 0;
                free(resp);
                return NULL;
            }
            if ((pfds[0].revents & POLLERR) && !(pfds[0].revents & POLLIN)) {
                drain_stderr_nonblocking(c);
                set_stdio_err(out_err, err_sz, "stdio read failed: pipe error");
                c->framer.head = c->framer.tail = 0;
                free(resp);
                return NULL;
            }
            if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t r = read(c->read_fd, c->framer.buf, MCP_IO_BUFFER_SIZE);
                if (r == 0) {
                    /* EOF */
                    drain_stderr_nonblocking(c);
                    if (n > 0) {
                        resp[n] = '\0';
                        while (n > 0 && (resp[n - 1] == '\n' || resp[n - 1] == '\r')) {
                            resp[--n] = '\0';
                        }
                        if (!stdio_is_jsonrpc_notification(resp) &&
                            !stdio_handle_non_matching_frame(c, resp, expected_id, deadline_ms)) {
                            return resp;
                        }
                    }
                    if (c->last_error[0] != '\0') {
                        /* Explicit precision truncation: last_error(1024B) may exceed the caller's 256B out_err,
                           keep at most 250 bytes to accommodate trailing NUL, eliminating -Wformat-truncation */
                        set_stdio_err(out_err, err_sz, "%.250s", c->last_error);
                    } else {
                        set_stdio_err(out_err, err_sz, "stdio child produced no response");
                    }
                    c->framer.head = c->framer.tail = 0;
                    free(resp);
                    return NULL;
                }
                if (r < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                        continue;
                    }
                    set_stdio_err(out_err, err_sz, "stdio read failed: %s", strerror(errno));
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
    set_stdio_err(out_err, err_sz, "stdio response frame exceeded 1MB limit");
    free(resp);
    return NULL;
}
