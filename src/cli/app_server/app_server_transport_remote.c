#include "cli/app_server/app_server_transport_priv.h"
#include "cli/exec/coding_cli_priv.h"

#include <curl/curl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

int
app_srv_listen_unix(const char* sock_path)
{
    if (!sock_path || !sock_path[0]) {
        return -1;
    }
    struct sockaddr_un addr;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "app-server: unix socket path too long: %s\n", sock_path);
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    (void)unlink(sock_path);
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "app-server: bind(%s) failed: %s\n", sock_path, strerror(errno));
        close(fd);
        return -1;
    }
    (void)chmod(sock_path, 0600);
    if (listen(fd, 4) != 0) {
        close(fd);
        (void)unlink(sock_path);
        return -1;
    }
    return fd;
}

static int
unix_connect(const char* sock_path)
{
    struct sockaddr_un addr;
    if (!sock_path || strlen(sock_path) >= sizeof(addr.sun_path)) {
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int
send_json_line_fd(int fd, const csilk_json_t* obj)
{
    size_t len = 0;
    char*  s = csilk_json_serialize(obj, &len);
    if (!s) {
        return -1;
    }
    size_t off = 0;
    int    rc = 0;
    while (off < len) {
        ssize_t w = write(fd, s + off, len - off);
        if (w <= 0) {
            rc = -1;
            break;
        }
        off += (size_t)w;
    }
    if (rc == 0 && write(fd, "\n", 1) != 1) {
        rc = -1;
    }
    free(s);
    return rc;
}

static int
remote_unix_turn(int         sock_fd,
                 int*        seq,
                 const char* model,
                 const char* prompt,
                 bool        json_out,
                 char**      out_last_msg)
{
    if (out_last_msg) *out_last_msg = NULL;
    csilk_json_t* treq = csilk_json_object();
    csilk_json_add_string(treq, "jsonrpc", "2.0");
    csilk_json_add_int(treq, "id", ++(*seq));
    csilk_json_add_string(treq, "method", "turn/start");
    csilk_json_t* tp = csilk_json_object();
    csilk_json_add_string(tp, "prompt", prompt ? prompt : "");
    if (model && model[0]) {
        csilk_json_add_string(tp, "model", model);
    }
    csilk_json_add_object(treq, "params", tp);
    if (send_json_line_fd(sock_fd, treq) != 0) {
        csilk_json_free(treq);
        return 1;
    }
    csilk_json_free(treq);

    FILE*  rfp = fdopen(dup(sock_fd), "r");
    if (!rfp) {
        return 1;
    }
    char*  line = NULL;
    size_t cap = 0;
    char*  acc = NULL;
    size_t acc_len = 0;
    int    exit_rc = 0;
    while (getline(&line, &cap, rfp) >= 0) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0) continue;
        csilk_json_t* msg = csilk_json_parse(line);
        if (!msg) continue;
        const char* m = csilk_json_get_string(msg, "method");
        const csilk_json_t* p = csilk_json_get(msg, "params");
        if (m && strcmp(m, "turn/delta") == 0 && p) {
            const char* c = csilk_json_get_string(p, "content");
            if (c && c[0]) {
                size_t cl = strlen(c);
                char* nb = (char*)realloc(acc, acc_len + cl + 1);
                if (nb) {
                    acc = nb;
                    memcpy(acc + acc_len, c, cl);
                    acc_len += cl;
                    acc[acc_len] = '\0';
                }
                if (!json_out) {
                    fputs(c, stdout);
                    fflush(stdout);
                }
            }
        } else if (m && json_out) {
            printf("%s\n", line);
            fflush(stdout);
        }
        if (m && strcmp(m, "turn/error") == 0) {
            exit_rc = 1;
            const char* em = p ? csilk_json_get_string(p, "message") : NULL;
            if (!json_out && em) fprintf(stderr, "Error: %s\n", em);
            csilk_json_free(msg);
            break;
        }
        if (m && strcmp(m, "turn/done") == 0) {
            if (!json_out) {
                fputs("\n", stdout);
                fflush(stdout);
            }
            csilk_json_free(msg);
            break;
        }
        csilk_json_free(msg);
    }
    free(line);
    fclose(rfp);
    if (out_last_msg) {
        *out_last_msg = acc ? acc : strdup("");
    } else {
        free(acc);
    }
    return exit_rc;
}

typedef struct {
    bool   json_out;
    char*  acc;
    size_t acc_len;
    char*  line_buf;
    size_t line_len;
} sse_cli_ctx_t;

static void
sse_cli_process_line(sse_cli_ctx_t* ctx, const char* line, size_t llen)
{
    while (llen > 0 && line[llen - 1] == '\r') llen--;
    if (llen > 5 && strncmp(line, "data:", 5) == 0) {
        const char* d = line + 5;
        while (*d == ' ' && (size_t)(d - line) < llen) d++;
        size_t dlen = (size_t)((line + llen) - d);
        char*  tmp = (char*)malloc(dlen + 1);
        if (tmp) {
            memcpy(tmp, d, dlen);
            tmp[dlen] = '\0';
            csilk_json_t* j = csilk_json_parse(tmp);
            free(tmp);
            const char* content = j ? csilk_json_get_string(j, "content") : NULL;
            if (content && content[0]) {
                fputs(content, stdout);
                fflush(stdout);
                size_t cl = strlen(content);
                char*  nb = (char*)realloc(ctx->acc, ctx->acc_len + cl + 1);
                if (nb) {
                    ctx->acc = nb;
                    memcpy(ctx->acc + ctx->acc_len, content, cl);
                    ctx->acc_len += cl;
                    ctx->acc[ctx->acc_len] = '\0';
                }
            }
            csilk_json_free(j);
        }
    }
}

static size_t
sse_cli_write_cb(void* ptr, size_t size, size_t nmemb, void* udata)
{
    size_t         total = size * nmemb;
    sse_cli_ctx_t* ctx = (sse_cli_ctx_t*)udata;
    if (ctx->json_out) {
        fwrite(ptr, 1, total, stdout);
        fflush(stdout);
        return total;
    }
    char* nb = (char*)realloc(ctx->line_buf, ctx->line_len + total + 1);
    if (!nb) return 0;
    ctx->line_buf = nb;
    memcpy(ctx->line_buf + ctx->line_len, ptr, total);
    ctx->line_len += total;
    ctx->line_buf[ctx->line_len] = '\0';

    char* p = ctx->line_buf;
    for (;;) {
        char* nl = strchr(p, '\n');
        if (!nl) break;
        sse_cli_process_line(ctx, p, (size_t)(nl - p));
        p = nl + 1;
    }
    size_t rem = ctx->line_len - (size_t)(p - ctx->line_buf);
    if (rem > 0 && p != ctx->line_buf) {
        memmove(ctx->line_buf, p, rem);
    }
    ctx->line_len = rem;
    ctx->line_buf[rem] = '\0';
    return total;
}

static int
remote_http_turn(const char* base_url,
                 const char* token_env,
                 const char* model,
                 const char* prompt,
                 bool        json_out,
                 char**      out_last_msg)
{
    CURL* curl = curl_easy_init();
    if (!curl) return 1;
    char url[1024];
    size_t bl = strlen(base_url);
    while (bl > 0 && base_url[bl - 1] == '/') bl--;
    snprintf(url, sizeof(url), "%.*s/api/ai/chat/stream", (int)bl, base_url);

    csilk_json_t* body = csilk_json_object();
    csilk_json_add_string(body, "prompt", prompt ? prompt : "");
    if (model && model[0]) csilk_json_add_string(body, "model", model);
    char* bstr = csilk_json_serialize(body, NULL);
    csilk_json_free(body);

    struct curl_slist* hdrs = NULL;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    hdrs = curl_slist_append(hdrs, "Accept: text/event-stream");
    const char* env_name = (token_env && token_env[0]) ? token_env : "PICO_AGENT_TOKEN";
    const char* tok = getenv(env_name);
    if (tok && tok[0] && !strpbrk(tok, "\r\n")) {
        char ah[1024];
        snprintf(ah, sizeof(ah), "Authorization: Bearer %s", tok);
        hdrs = curl_slist_append(hdrs, ah);
    }

    sse_cli_ctx_t ctx = {.json_out = json_out, .acc = NULL, .acc_len = 0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, bstr ? bstr : "{}");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, sse_cli_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 120000L);
    CURLcode rc = curl_easy_perform(curl);
    long     code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    free(bstr);
    if (!json_out && ctx.line_buf && ctx.line_len > 0) {
        sse_cli_process_line(&ctx, ctx.line_buf, ctx.line_len);
    }
    free(ctx.line_buf);
    if (!json_out && rc == CURLE_OK) {
        fputs("\n", stdout);
        fflush(stdout);
    }
    if (out_last_msg) {
        *out_last_msg = ctx.acc ? ctx.acc : strdup("");
    } else {
        free(ctx.acc);
    }
    return (rc == CURLE_OK && code >= 200 && code < 300) ? 0 : 1;
}

int
pico_remote_run_exec(const char* remote_url,
                     const char* token_env,
                     const char* model,
                     const char* prompt,
                     bool        json_out,
                     const char* output_last_msg)
{
    if (!remote_url || !remote_url[0]) {
        fprintf(stderr, "Error: --remote address is empty\n");
        return 1;
    }
    char* last_msg = NULL;
    int   rc = 1;
    if (strncmp(remote_url, "unix://", 7) == 0) {
        int fd = unix_connect(remote_url + 7);
        if (fd < 0) {
            fprintf(stderr, "Error: failed to connect to remote unix socket %s\n", remote_url + 7);
            return 1;
        }
        int seq = 0;
        csilk_json_t* init_req = csilk_json_object();
        csilk_json_add_string(init_req, "jsonrpc", "2.0");
        csilk_json_add_int(init_req, "id", ++seq);
        csilk_json_add_string(init_req, "method", "initialize");
        csilk_json_add_object(init_req, "params", csilk_json_object());
        (void)send_json_line_fd(fd, init_req);
        csilk_json_free(init_req);
        rc = remote_unix_turn(fd, &seq, model, prompt, json_out, &last_msg);
        close(fd);
    } else if (strncmp(remote_url, "ws://", 5) == 0) {
        int fd = app_server_transport_priv_ws_client_connect(remote_url + 5, token_env);
        if (fd < 0) {
            fprintf(stderr, "Error: failed to connect to remote WebSocket %s\n", remote_url);
            return 1;
        }
        int seq = 0;
        csilk_json_t* init_req = csilk_json_object();
        csilk_json_add_string(init_req, "jsonrpc", "2.0");
        csilk_json_add_int(init_req, "id", ++seq);
        csilk_json_add_string(init_req, "method", "initialize");
        csilk_json_add_object(init_req, "params", csilk_json_object());
        (void)app_server_transport_priv_ws_send_json_masked(fd, init_req);
        csilk_json_free(init_req);
        rc = app_server_transport_priv_remote_ws_turn(fd, &seq, model, prompt, json_out, &last_msg);
        (void)app_server_transport_priv_ws_send_frame(fd, 0x08U, NULL, 0, true);
        close(fd);
    } else if (strncmp(remote_url, "http://", 7) == 0 || strncmp(remote_url, "https://", 8) == 0) {
        rc = remote_http_turn(remote_url, token_env, model, prompt, json_out, &last_msg);
    } else {
        fprintf(stderr, "Error: unsupported --remote scheme (use unix://, ws://, http://, or https://): %s\n", remote_url);
        return 1;
    }
    if (output_last_msg && output_last_msg[0] && last_msg) {
        (void)coding_cli_write_output_file_atomic(output_last_msg, last_msg);
    }
    free(last_msg);
    return rc;
}

int
pico_remote_run_repl(const char* remote_url,
                     const char* token_env,
                     const char* model,
                     const char* initial_prompt)
{
    if (initial_prompt && initial_prompt[0]) {
        return pico_remote_run_exec(remote_url, token_env, model, initial_prompt, false, NULL);
    }
    fprintf(stdout, "Connected to remote %s (type /exit to quit)\n", remote_url);
    char*  line = NULL;
    size_t cap = 0;
    while (fprintf(stdout, "> ") >= 0 && fflush(stdout) == 0 && getline(&line, &cap, stdin) >= 0) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0) continue;
        if (strcmp(line, "/exit") == 0 || strcmp(line, "/quit") == 0) break;
        (void)pico_remote_run_exec(remote_url, token_env, model, line, false, NULL);
    }
    free(line);
    return 0;
}
