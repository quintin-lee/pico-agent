#include "cli/config/coding_config_runtime.h"
#include "cli/exec/coding_cli.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/runtime/loop_segment_internal.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* Mock OpenAI Chat Completions & Responses API HTTP server                   */
/* -------------------------------------------------------------------------- */

typedef enum {
    RESP_TOOL_CALL = 0,
    RESP_FINAL_TEXT,
    RESP_CHECKPOINT_TEXT,
    RESP_CHECKPOINT_TOOL_AND_TEXT,
    RESP_EMPTY_TEXT,
    RESP_HTTP_500,
    RESP_WRAP_TEXT,
} mock_resp_kind_t;

typedef struct {
    mock_resp_kind_t kind;
    int              prompt_tokens;
    int              completion_tokens;
    int              delay_ms;
    const char*      text;
    const char*      response_id;
    volatile bool*   cancel_on_hit;
} mock_step_t;

typedef struct {
    int             req_index;
    char            path[64];
    int             tool_count;
    int             msg_count;
    bool            has_prev_response_id;
    char            prev_response_id[128];
    bool            has_store_true;
    bool            saw_ckpt_prompt;
    bool            saw_ckpt_marker;
    bool            saw_cont_notice;
    bool            saw_wrap_notice;
    char            raw_body[32768];
} mock_req_rec_t;

#define MAX_MOCK_REQS 32
#define MAX_MOCK_STEPS 16

typedef struct {
    int             listen_fd;
    int             port;
    pthread_t       thread;
    atomic_bool     stop;
    pthread_mutex_t lock;
    mock_step_t     steps[MAX_MOCK_STEPS];
    int             step_count;
    int             step_cursor;
    mock_req_rec_t  reqs[MAX_MOCK_REQS];
    int             req_count;
    bool            responses_mode;
} mock_srv_t;

static mock_srv_t g_srv;

static void
write_all_fd(int fd, const char* data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += (size_t)n;
    }
}

static void
send_http_json(int fd, int code, const char* status_text, const char* body)
{
    char hdr[256];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n\r\n",
                        code, status_text, strlen(body));
    write_all_fd(fd, hdr, (size_t)hlen);
    write_all_fd(fd, body, strlen(body));
}

static void
mock_reset(bool responses_mode)
{
    pthread_mutex_lock(&g_srv.lock);
    memset(g_srv.steps, 0, sizeof(g_srv.steps));
    memset(g_srv.reqs, 0, sizeof(g_srv.reqs));
    g_srv.step_count = 0;
    g_srv.step_cursor = 0;
    g_srv.req_count = 0;
    g_srv.responses_mode = responses_mode;
    pthread_mutex_unlock(&g_srv.lock);
}

static void
mock_push(mock_step_t s)
{
    pthread_mutex_lock(&g_srv.lock);
    assert(g_srv.step_count < MAX_MOCK_STEPS);
    g_srv.steps[g_srv.step_count++] = s;
    pthread_mutex_unlock(&g_srv.lock);
}

static void
respond_chat_step(int fd, const mock_step_t* s, int seq)
{
    if (s->kind == RESP_HTTP_500) {
        send_http_json(fd, 500, "Internal Server Error",
                       "{\"error\":{\"message\":\"mock failure\",\"type\":\"server_error\"}}");
        return;
    }
    csilk_json_t* root = csilk_json_object();
    char id_buf[64];
    snprintf(id_buf, sizeof(id_buf), "chatcmpl-%d", seq);
    csilk_json_add_string(root, "id", id_buf);
    csilk_json_add_string(root, "object", "chat.completion");
    csilk_json_add_string(root, "model", "mock-model");

    csilk_json_t* choices = csilk_json_array();
    csilk_json_t* ch = csilk_json_object();
    csilk_json_add_int(ch, "index", 0);
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "role", "assistant");

    if (s->kind == RESP_TOOL_CALL || s->kind == RESP_CHECKPOINT_TOOL_AND_TEXT) {
        csilk_json_add_string(msg, "content", s->text ? s->text : "");
        csilk_json_t* tcs = csilk_json_array();
        csilk_json_t* tc = csilk_json_object();
        char call_id[64];
        snprintf(call_id, sizeof(call_id), "call_%d", seq);
        csilk_json_add_string(tc, "id", call_id);
        csilk_json_add_string(tc, "type", "function");
        csilk_json_t* fn = csilk_json_object();
        csilk_json_add_string(fn, "name", "list_dir");
        csilk_json_add_string(fn, "arguments", "{\"path\":\".\"}");
        csilk_json_add_object(tc, "function", fn);
        csilk_json_array_append(tcs, tc);
        csilk_json_add_array(msg, "tool_calls", tcs);
        csilk_json_add_string(ch, "finish_reason", "tool_calls");
    } else if (s->kind == RESP_EMPTY_TEXT) {
        csilk_json_add_string(msg, "content", "");
        csilk_json_add_string(ch, "finish_reason", "stop");
    } else {
        csilk_json_add_string(msg, "content", s->text ? s->text : "OK");
        csilk_json_add_string(ch, "finish_reason", "stop");
    }
    csilk_json_add_object(ch, "message", msg);
    csilk_json_array_append(choices, ch);
    csilk_json_add_array(root, "choices", choices);

    csilk_json_t* usage = csilk_json_object();
    csilk_json_add_int(usage, "prompt_tokens", s->prompt_tokens > 0 ? s->prompt_tokens : 10);
    csilk_json_add_int(usage, "completion_tokens", s->completion_tokens > 0 ? s->completion_tokens : 5);
    csilk_json_add_int(usage, "total_tokens",
                       (s->prompt_tokens > 0 ? s->prompt_tokens : 10) +
                           (s->completion_tokens > 0 ? s->completion_tokens : 5));
    csilk_json_add_object(root, "usage", usage);

    char* body = csilk_json_serialize(root, NULL);
    csilk_json_free(root);
    send_http_json(fd, 200, "OK", body ? body : "{}");
    free(body);
}

static void
respond_responses_step(int fd, const mock_step_t* s, int seq)
{
    if (s->kind == RESP_HTTP_500) {
        send_http_json(fd, 500, "Internal Server Error",
                       "{\"error\":{\"message\":\"mock failure\",\"type\":\"server_error\"}}");
        return;
    }
    csilk_json_t* root = csilk_json_object();
    char id_buf[64];
    snprintf(id_buf, sizeof(id_buf), "%s", s->response_id ? s->response_id : "resp_mock");
    if (!s->response_id) {
        snprintf(id_buf, sizeof(id_buf), "resp_%d", seq);
    }
    csilk_json_add_string(root, "id", id_buf);
    csilk_json_add_string(root, "object", "response");
    csilk_json_add_string(root, "status", "completed");
    csilk_json_add_string(root, "model", "mock-model");

    csilk_json_t* out = csilk_json_array();
    if (s->kind == RESP_TOOL_CALL || s->kind == RESP_CHECKPOINT_TOOL_AND_TEXT) {
        if (s->text && s->text[0]) {
            csilk_json_t* m = csilk_json_object();
            csilk_json_add_string(m, "type", "message");
            csilk_json_add_string(m, "role", "assistant");
            csilk_json_t* c = csilk_json_array();
            csilk_json_t* part = csilk_json_object();
            csilk_json_add_string(part, "type", "output_text");
            csilk_json_add_string(part, "text", s->text);
            csilk_json_array_append(c, part);
            csilk_json_add_array(m, "content", c);
            csilk_json_array_append(out, m);
        }
        csilk_json_t* fc = csilk_json_object();
        char call_id[64];
        snprintf(call_id, sizeof(call_id), "call_%d", seq);
        csilk_json_add_string(fc, "type", "function_call");
        csilk_json_add_string(fc, "call_id", call_id);
        csilk_json_add_string(fc, "name", "list_dir");
        csilk_json_add_string(fc, "arguments", "{\"path\":\".\"}");
        csilk_json_array_append(out, fc);
    } else {
        csilk_json_t* m = csilk_json_object();
        csilk_json_add_string(m, "type", "message");
        csilk_json_add_string(m, "role", "assistant");
        csilk_json_t* c = csilk_json_array();
        csilk_json_t* part = csilk_json_object();
        csilk_json_add_string(part, "type", "output_text");
        csilk_json_add_string(part, "text",
                              (s->kind == RESP_EMPTY_TEXT) ? "" : (s->text ? s->text : "OK"));
        csilk_json_array_append(c, part);
        csilk_json_add_array(m, "content", c);
        csilk_json_array_append(out, m);
    }
    csilk_json_add_array(root, "output", out);

    csilk_json_t* usage = csilk_json_object();
    int pt = s->prompt_tokens > 0 ? s->prompt_tokens : 10;
    int ct = s->completion_tokens > 0 ? s->completion_tokens : 5;
    csilk_json_add_int(usage, "input_tokens", pt);
    csilk_json_add_int(usage, "output_tokens", ct);
    csilk_json_add_int(usage, "total_tokens", pt + ct);
    csilk_json_add_object(root, "usage", usage);

    char* body = csilk_json_serialize(root, NULL);
    csilk_json_free(root);
    send_http_json(fd, 200, "OK", body ? body : "{}");
    free(body);
}

static char*
read_http_request(int fd, char* out_path, size_t path_cap)
{
    size_t cap = 65536;
    char* buf = malloc(cap);
    if (!buf) return NULL;
    size_t len = 0;
    char* hdr_end = NULL;
    size_t content_len = 0;

    while (len + 1 < cap) {
        ssize_t n = recv(fd, buf + len, cap - len - 1, 0);
        if (n <= 0) break;
        len += (size_t)n;
        buf[len] = '\0';
        if (!hdr_end) {
            hdr_end = strstr(buf, "\r\n\r\n");
            if (hdr_end) {
                const char* cl = strcasestr(buf, "Content-Length:");
                if (cl) content_len = (size_t)strtoul(cl + 15, NULL, 10);
            }
        }
        if (hdr_end) {
            size_t body_got = len - (size_t)((hdr_end + 4) - buf);
            if (body_got >= content_len) break;
        }
    }
    if (!hdr_end) {
        free(buf);
        return NULL;
    }
    if (out_path && path_cap > 0) {
        const char* sp1 = strchr(buf, ' ');
        const char* sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
        if (sp1 && sp2 && sp2 > sp1 + 1) {
            size_t pl = (size_t)(sp2 - (sp1 + 1));
            if (pl >= path_cap) pl = path_cap - 1;
            memcpy(out_path, sp1 + 1, pl);
            out_path[pl] = '\0';
        } else {
            out_path[0] = '\0';
        }
    }
    char* body = strdup(hdr_end + 4);
    free(buf);
    return body;
}

static void*
mock_server_thread(void* arg)
{
    (void)arg;
    while (!atomic_load(&g_srv.stop)) {
        struct sockaddr_in cli;
        socklen_t clen = sizeof(cli);
        int fd = accept(g_srv.listen_fd, (struct sockaddr*)&cli, &clen);
        if (fd < 0) {
            if (atomic_load(&g_srv.stop)) break;
            continue;
        }
        char path[64] = {0};
        char* body = read_http_request(fd, path, sizeof(path));
        if (!body) {
            close(fd);
            continue;
        }

        mock_step_t step = {.kind = RESP_FINAL_TEXT, .text = "DEFAULT_FINAL"};
        int seq = 0;
        bool is_resp = false;

        pthread_mutex_lock(&g_srv.lock);
        is_resp = g_srv.responses_mode || (strstr(path, "/responses") != NULL);
        seq = g_srv.req_count;
        if (g_srv.req_count < MAX_MOCK_REQS) {
            mock_req_rec_t* r = &g_srv.reqs[g_srv.req_count];
            r->req_index = seq;
            snprintf(r->path, sizeof(r->path), "%s", path);
            snprintf(r->raw_body, sizeof(r->raw_body), "%s", body);
            r->saw_ckpt_prompt = strstr(body, "[System checkpoint]") != NULL;
            r->saw_ckpt_marker = strstr(body, "CHECKPOINT_SUMMARY_SECRET_MARKER") != NULL;
            r->saw_cont_notice = strstr(body, "[System continuation]") != NULL;
            r->saw_wrap_notice = strstr(body, "[Runtime notice] Execution limit reached") != NULL;

            csilk_json_t* j = csilk_json_parse(body);
            if (j) {
                const csilk_json_t* tools = csilk_json_get(j, "tools");
                r->tool_count = (tools && csilk_json_is_array(tools))
                                    ? (int)csilk_json_array_size(tools) : 0;
                const csilk_json_t* msgs = csilk_json_get(j, is_resp ? "input" : "messages");
                r->msg_count = (msgs && csilk_json_is_array(msgs))
                                   ? (int)csilk_json_array_size(msgs) : 0;
                const char* prev = csilk_json_get_string(j, "previous_response_id");
                if (prev && prev[0]) {
                    r->has_prev_response_id = true;
                    snprintf(r->prev_response_id, sizeof(r->prev_response_id), "%s", prev);
                }
                const csilk_json_t* st = csilk_json_get(j, "store");
                if (st && csilk_json_is_bool(st) && csilk_json_bool_value(st)) {
                    r->has_store_true = true;
                }
                csilk_json_free(j);
            }
            g_srv.req_count++;
        }
        if (g_srv.step_cursor < g_srv.step_count) {
            step = g_srv.steps[g_srv.step_cursor++];
        }
        pthread_mutex_unlock(&g_srv.lock);
        free(body);

        if (step.delay_ms > 0) {
            struct timespec ts = {
                .tv_sec = step.delay_ms / 1000,
                .tv_nsec = (step.delay_ms % 1000) * 1000000L,
            };
            nanosleep(&ts, NULL);
        }
        if (step.cancel_on_hit) {
            *(step.cancel_on_hit) = true;
        }
        if (is_resp) {
            respond_responses_step(fd, &step, seq);
        } else {
            respond_chat_step(fd, &step, seq);
        }
        close(fd);
    }
    return NULL;
}

static void
mock_start(void)
{
    memset(&g_srv, 0, sizeof(g_srv));
    pthread_mutex_init(&g_srv.lock, NULL);
    g_srv.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(g_srv.listen_fd >= 0);
    int opt = 1;
    setsockopt(g_srv.listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(g_srv.listen_fd, (struct sockaddr*)&addr, sizeof(addr)) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(g_srv.listen_fd, (struct sockaddr*)&addr, &alen) == 0);
    g_srv.port = ntohs(addr.sin_port);
    assert(listen(g_srv.listen_fd, 16) == 0);
    atomic_store(&g_srv.stop, false);
    assert(pthread_create(&g_srv.thread, NULL, mock_server_thread, NULL) == 0);
}

static void
mock_stop(void)
{
    atomic_store(&g_srv.stop, true);
    shutdown(g_srv.listen_fd, SHUT_RDWR);
    close(g_srv.listen_fd);
    pthread_join(g_srv.thread, NULL);
    pthread_mutex_destroy(&g_srv.lock);
}

/* -------------------------------------------------------------------------- */
/* Callback capture                                                           */
/* -------------------------------------------------------------------------- */

typedef struct {
    char visible[8192];
    int  seg_calls;
    int  last_seg_completed;
    int  last_max_segs;
    int  last_seg_iters;
    int  last_total_iters;
    int  done_calls;
} cb_cap_t;

static void
cap_text(const char* chunk, void* u)
{
    cb_cap_t* c = (cb_cap_t*)u;
    if (!chunk) return;
    size_t cur = strlen(c->visible);
    size_t rem = sizeof(c->visible) - cur - 1;
    strncat(c->visible, chunk, rem);
}

static void
cap_seg(int seg_done, int max_segs, int seg_iters, int total_iters,
        const ai_runtime_stats_t* stats, void* u)
{
    (void)stats;
    cb_cap_t* c = (cb_cap_t*)u;
    c->seg_calls++;
    c->last_seg_completed = seg_done;
    c->last_max_segs = max_segs;
    c->last_seg_iters = seg_iters;
    c->last_total_iters = total_iters;
}

static void
cap_done(const ai_runtime_stats_t* stats, void* u)
{
    (void)stats;
    cb_cap_t* c = (cb_cap_t*)u;
    c->done_calls++;
}

static void
init_ctx(ai_runtime_context_t* ctx, const char* ws, const char* provider,
         const pico_task_limits_cfg_t* tcfg, int max_turns)
{
    ai_runtime_context_init(ctx);
    ctx->user_id = 1;
    ctx->enable_coding_tools = true;
    ctx->disable_stream = true;
    ctx->sandbox_mode = AI_SANDBOX_READ_ONLY;
    ctx->approval_policy = AI_APPROVAL_NEVER;
    snprintf(ctx->workspace_root, sizeof(ctx->workspace_root), "%s", ws);
    snprintf(ctx->provider_id, sizeof(ctx->provider_id), "%s", provider);
    snprintf(ctx->model_name, sizeof(ctx->model_name), "mock-model");
    if (tcfg) {
        pico_coding_config_apply_task_limits(ctx, max_turns, tcfg);
    } else {
        ctx->limits.max_iterations = max_turns;
    }
    csilk_json_t* u = csilk_json_object();
    csilk_json_add_string(u, "role", "user");
    csilk_json_add_string(u, "content", "Do multi-step work");
    csilk_json_array_append(ctx->messages, u);
}

static void
cap_tool_result_sleep(const char* id, const char* name, const char* result_json, void* u)
{
    (void)id;
    (void)name;
    (void)result_json;
    (void)u;
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 40 * 1000000L};
    nanosleep(&ts, NULL);
}

static ai_runtime_callbacks_t
make_cbs(void)
{
    return (ai_runtime_callbacks_t){
        .on_text_chunk = cap_text,
        .on_segment = cap_seg,
        .on_done = cap_done,
    };
}

static void
write_text(const char* p, const char* s)
{
    FILE* f = fopen(p, "wb");
    assert(f != NULL);
    fwrite(s, 1, strlen(s), f);
    fclose(f);
}

int
main(void)
{
    char tmpl[] = "/tmp/pico-ac-rt-XXXXXX";
    char* base = mkdtemp(tmpl);
    assert(base != NULL);
    char home[512], ws[512], cfg_path[600];
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(ws, sizeof(ws), "%s/ws", base);
    snprintf(cfg_path, sizeof(cfg_path), "%s/ai.json", home);
    mkdir(home, 0755);
    mkdir(ws, 0755);
    setenv("PICO_AGENT_HOME", home, 1);
    setenv("HOME", home, 1);
    setenv("PICO_AGENT_AI_ALLOW_LOCAL", "1", 1);

    mock_start();
    char ai_cfg[1024];
    snprintf(ai_cfg, sizeof(ai_cfg),
             "{\n"
             "  \"providers\": [\n"
             "    {\"id\":\"mock\",\"name\":\"Mock\",\"driver\":\"openai\",\"api_key\":\"sk-mock\","
             "     \"base_url\":\"http://127.0.0.1:%d/v1\",\"models\":[\"mock-model\"]},\n"
             "    {\"id\":\"mock_resp\",\"name\":\"MockResp\",\"driver\":\"responses\",\"api_key\":\"sk-mock\","
             "     \"base_url\":\"http://127.0.0.1:%d/v1\",\"models\":[\"mock-model\"]}\n"
             "  ],\n"
             "  \"default_provider\":\"mock\",\"default_model\":\"mock-model\",\"context_size\":20\n"
             "}\n", g_srv.port, g_srv.port);
    write_text(cfg_path, ai_cfg);
    char err[256] = {0};
    assert(pico_local_runtime_init(cfg_path, err, sizeof(err)) == 0);

    ai_runtime_callbacks_t cbs = make_cbs();

    /* 1. Happy path: seg1 tool call -> hidden ckpt -> seg2 final */
    {
        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL, .prompt_tokens = 20, .completion_tokens = 10});
        mock_push((mock_step_t){.kind = RESP_CHECKPOINT_TEXT, .text = "CHECKPOINT_SUMMARY_SECRET_MARKER",
                                .prompt_tokens = 30, .completion_tokens = 15});
        mock_push((mock_step_t){.kind = RESP_FINAL_TEXT, .text = "FINAL_SEG2_ANSWER",
                                .prompt_tokens = 40, .completion_tokens = 20});

        pico_task_limits_cfg_t tcfg = {.auto_continue = true, .max_segments = 2};
        ai_runtime_context_t ctx;
        init_ctx(&ctx, ws, "mock", &tcfg, 1);
        cb_cap_t cap = {0};
        ai_runtime_status_t st = ai_runtime_execute_stream(NULL, &ctx, &cbs, &cap);
        assert(st.code == AI_RUNTIME_ERR_OK);
        assert(ctx.stats.segments_used == 2);
        assert(ctx.stats.iterations_done == 1);
        assert(ctx.stats.total_tokens == 135);
        assert(strcmp(ctx.stats.finish_reason, "stop") == 0);
        assert(ctx.stats.budget_reason[0] == '\0');
        assert(strstr(cap.visible, "FINAL_SEG2_ANSWER") != NULL);
        assert(strstr(cap.visible, "CHECKPOINT_SUMMARY_SECRET_MARKER") == NULL);
        assert(strstr(cap.visible, "[System checkpoint]") == NULL);
        assert(strstr(cap.visible, "[System continuation]") == NULL);
        assert(cap.seg_calls == 1 && cap.last_seg_completed == 1 && cap.last_max_segs == 2);
        assert(cap.last_seg_iters == 1 && cap.last_total_iters == 1);
        assert(cap.done_calls == 1);
        assert(g_srv.req_count == 3);
        assert(g_srv.reqs[1].tool_count == 0 && g_srv.reqs[1].saw_ckpt_prompt);
        assert(g_srv.reqs[2].saw_ckpt_marker && g_srv.reqs[2].saw_cont_notice);
        ai_runtime_context_free(&ctx);
        printf("[PASS] 1. Happy path\n");
    }

    /* 2. Responses API chaining reset across hidden checkpoint */
    {
        mock_reset(true);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL, .response_id = "resp_seg1"});
        mock_push((mock_step_t){.kind = RESP_CHECKPOINT_TEXT, .text = "CHECKPOINT_SUMMARY_SECRET_MARKER",
                                .response_id = "resp_ckpt"});
        mock_push((mock_step_t){.kind = RESP_FINAL_TEXT, .text = "RESP_FINAL",
                                .response_id = "resp_seg2"});

        pico_task_limits_cfg_t tcfg = {.auto_continue = true, .max_segments = 2};
        ai_runtime_context_t ctx;
        init_ctx(&ctx, ws, "mock_resp", &tcfg, 1);
        cb_cap_t cap = {0};
        ai_runtime_status_t st = ai_runtime_execute_stream(NULL, &ctx, &cbs, &cap);
        assert(st.code == AI_RUNTIME_ERR_OK);
        assert(g_srv.req_count == 3);
        assert(g_srv.reqs[0].has_store_true);
        assert(!g_srv.reqs[1].has_prev_response_id);
        assert(!g_srv.reqs[1].has_store_true);
        assert(!g_srv.reqs[2].has_prev_response_id);
        assert(g_srv.reqs[2].has_store_true);
        assert(g_srv.reqs[2].saw_ckpt_marker && g_srv.reqs[2].saw_cont_notice);
        assert(strcmp(ctx.stats.last_response_id, "resp_seg2") == 0);
        ai_runtime_context_free(&ctx);
        printf("[PASS] 2. Responses API chaining safety\n");
    }

    /* 3. max_segments cap -> no checkpoint, single visible wrap */
    {
        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL});
        mock_push((mock_step_t){.kind = RESP_WRAP_TEXT, .text = "WRAP_MAX_SEG"});

        pico_task_limits_cfg_t tcfg = {.auto_continue = true, .max_segments = 1};
        ai_runtime_context_t ctx;
        init_ctx(&ctx, ws, "mock", &tcfg, 1);
        cb_cap_t cap = {0};
        ai_runtime_status_t st = ai_runtime_execute_stream(NULL, &ctx, &cbs, &cap);
        assert(st.code == AI_RUNTIME_ERR_OK);
        assert(strcmp(ctx.stats.finish_reason, "budget") == 0);
        assert(strcmp(ctx.stats.budget_reason, "max_segments") == 0);
        assert(strstr(cap.visible, "WRAP_MAX_SEG") != NULL);
        assert(cap.seg_calls == 0);
        assert(g_srv.req_count == 2);
        assert(!g_srv.reqs[1].saw_ckpt_prompt && g_srv.reqs[1].saw_wrap_notice);
        ai_runtime_context_free(&ctx);
        printf("[PASS] 3. max_segments cap\n");
    }

    /* 4. Global token_budget (including explicit 32768 sentinel) */
    {
        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL, .prompt_tokens = 32760, .completion_tokens = 10});
        mock_push((mock_step_t){.kind = RESP_WRAP_TEXT, .text = "WRAP_TOK_32768"});

        pico_task_limits_cfg_t tcfg = {.auto_continue = true, .max_segments = 3, .task_token_budget = 32768};
        ai_runtime_context_t ctx;
        init_ctx(&ctx, ws, "mock", &tcfg, 1);
        assert(ctx.limits.token_budget == 32768);
        cb_cap_t cap = {0};
        ai_runtime_status_t st = ai_runtime_execute_stream(NULL, &ctx, &cbs, &cap);
        assert(st.code == AI_RUNTIME_ERR_OK);
        assert(strcmp(ctx.stats.budget_reason, "token_budget") == 0);
        assert(strcmp(ctx.stats.finish_reason, "budget") == 0);
        assert(cap.seg_calls == 0);
        assert(!g_srv.reqs[1].saw_ckpt_prompt && g_srv.reqs[1].saw_wrap_notice);
        ai_runtime_context_free(&ctx);

        /* tool_budget exhausted after segment 1 */
        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL});
        mock_push((mock_step_t){.kind = RESP_WRAP_TEXT, .text = "WRAP_TOOL"});
        init_ctx(&ctx, ws, "mock", NULL, 1);
        ctx.auto_continue = true;
        ctx.limits_explicit = true;
        ctx.limits.max_iterations = 1;
        ctx.limits.max_segments = 3;
        ctx.limits.tool_budget = 1;
        memset(&cap, 0, sizeof(cap));
        st = ai_runtime_execute_stream(NULL, &ctx, &cbs, &cap);
        assert(st.code == AI_RUNTIME_ERR_OK);
        assert(strcmp(ctx.stats.budget_reason, "tool_budget") == 0);
        assert(cap.seg_calls == 0);
        ai_runtime_context_free(&ctx);

        /* cost_budget pre-exhausted before segment boundary */
        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL});
        mock_push((mock_step_t){.kind = RESP_WRAP_TEXT, .text = "WRAP_COST"});
        pico_task_limits_cfg_t tcfg_cost = {.auto_continue = true, .max_segments = 3, .task_cost_budget_usd = 0.5};
        init_ctx(&ctx, ws, "mock", &tcfg_cost, 1);
        ctx.stats.total_cost = 0.5;
        memset(&cap, 0, sizeof(cap));
        st = ai_runtime_execute_stream(NULL, &ctx, &cbs, &cap);
        assert(st.code == AI_RUNTIME_ERR_OK);
        assert(strcmp(ctx.stats.budget_reason, "cost_budget") == 0);
        assert(cap.seg_calls == 0);
        ai_runtime_context_free(&ctx);
        printf("[PASS] 4. Global token/tool/cost budgets & sentinel 32768\n");
    }

    /* 5. Checkpoint post-check exhausts budget -> no seg2, visible wrap */
    {
        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL, .prompt_tokens = 100, .completion_tokens = 50});
        mock_push((mock_step_t){.kind = RESP_CHECKPOINT_TEXT, .text = "CHECKPOINT_SUMMARY_SECRET_MARKER",
                                .prompt_tokens = 500, .completion_tokens = 500});
        mock_push((mock_step_t){.kind = RESP_WRAP_TEXT, .text = "WRAP_AFTER_CKPT"});

        pico_task_limits_cfg_t tcfg = {.auto_continue = true, .max_segments = 3, .task_token_budget = 500};
        ai_runtime_context_t ctx;
        init_ctx(&ctx, ws, "mock", &tcfg, 1);
        cb_cap_t cap = {0};
        ai_runtime_status_t st = ai_runtime_execute_stream(NULL, &ctx, &cbs, &cap);
        assert(st.code == AI_RUNTIME_ERR_OK);
        assert(strcmp(ctx.stats.budget_reason, "token_budget") == 0);
        assert(cap.seg_calls == 0);
        assert(strstr(cap.visible, "WRAP_AFTER_CKPT") != NULL);
        assert(strstr(cap.visible, "CHECKPOINT_SUMMARY_SECRET_MARKER") == NULL);
        ai_runtime_context_free(&ctx);
        printf("[PASS] 5. Checkpoint post-check budget\n");
    }

    /* 6. Cancel during final iteration of final segment -> CANCELLED, not max_segments */
    {
        volatile bool cancel = false;
        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL, .cancel_on_hit = &cancel});

        pico_task_limits_cfg_t tcfg = {.auto_continue = true, .max_segments = 1};
        ai_runtime_context_t ctx;
        init_ctx(&ctx, ws, "mock", &tcfg, 1);
        ctx.cancel_token = &cancel;
        cb_cap_t cap = {0};
        ai_runtime_status_t st = ai_runtime_execute_stream(NULL, &ctx, &cbs, &cap);
        assert(st.code == AI_RUNTIME_ERR_CANCELLED);
        assert(cap.seg_calls == 0);
        assert(g_srv.req_count == 1);
        ai_runtime_context_free(&ctx);
        printf("[PASS] 6. Cancel on final iteration\n");
    }

    /* 7. Checkpoint failures: tool call WITH non-empty text, empty, HTTP 500 */
    {
        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL});
        mock_push((mock_step_t){.kind = RESP_CHECKPOINT_TOOL_AND_TEXT, .text = "CHECKPOINT_SUMMARY_SECRET_MARKER"});

        pico_task_limits_cfg_t tcfg = {.auto_continue = true, .max_segments = 2};
        ai_runtime_context_t ctx;
        init_ctx(&ctx, ws, "mock", &tcfg, 1);
        cb_cap_t cap = {0};
        ai_runtime_status_t st = ai_runtime_execute_stream(NULL, &ctx, &cbs, &cap);
        assert(st.code == AI_RUNTIME_ERR_MODEL);
        assert(strstr(st.message, "tool calls") != NULL);
        assert(cap.seg_calls == 0);
        assert(g_srv.req_count == 2); /* no wrap, no seg2 */
        assert(strstr(cap.visible, "CHECKPOINT_SUMMARY_SECRET_MARKER") == NULL);
        ai_runtime_context_free(&ctx);

        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL});
        for (int i = 0; i < 6; i++) {
            mock_push((mock_step_t){.kind = RESP_EMPTY_TEXT});
        }
        init_ctx(&ctx, ws, "mock", &tcfg, 1);
        memset(&cap, 0, sizeof(cap));
        st = ai_runtime_execute_stream(NULL, &ctx, &cbs, &cap);
        assert(st.code == AI_RUNTIME_ERR_MODEL);
        assert(strstr(st.message, "Empty checkpoint") != NULL ||
               strcasestr(st.detail, "empty") != NULL);
        assert(cap.seg_calls == 0);
        ai_runtime_context_free(&ctx);

        /* HTTP 500 during checkpoint (with PICO_AGENT_MODEL_RETRIES=0) */
        setenv("PICO_AGENT_MODEL_RETRIES", "0", 1);
        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL});
        mock_push((mock_step_t){.kind = RESP_HTTP_500});
        mock_push((mock_step_t){.kind = RESP_HTTP_500});
        init_ctx(&ctx, ws, "mock", &tcfg, 1);
        memset(&cap, 0, sizeof(cap));
        st = ai_runtime_execute_stream(NULL, &ctx, &cbs, &cap);
        unsetenv("PICO_AGENT_MODEL_RETRIES");
        assert(st.code == AI_RUNTIME_ERR_MODEL);
        assert(cap.seg_calls == 0);
        assert(g_srv.req_count == 2);
        ai_runtime_context_free(&ctx);
        printf("[PASS] 7. Checkpoint failure rejection (tool+text, empty, HTTP 500)\n");
    }

    /* 8. compacted_history strips hidden checkpoint user/assistant/continuation */
    {
        csilk_ai_message_t msgs[6] = {
            {.role = "user", .content = "[Compacted conversation summary] older work"},
            {.role = "assistant", .content = "Visible segment 1 note"},
            {.role = "user", .content = "[System checkpoint] Summarize state"},
            {.role = "assistant", .content = "CHECKPOINT_SUMMARY_SECRET_MARKER"},
            {.role = "user", .content = "[System continuation] Continue task"},
            {.role = "assistant", .content = "Visible segment 2 final"},
        };
        csilk_json_t* exp = coding_compact_export_history_from_ai_messages(
            msgs, 6, "mid_turn", "heuristic", 4, 1000, 200, NULL);
        assert(exp != NULL);
        char* s = csilk_json_serialize(exp, NULL);
        assert(s != NULL);
        assert(strstr(s, "Visible segment 1 note") != NULL);
        assert(strstr(s, "Visible segment 2 final") != NULL);
        assert(strstr(s, "[System checkpoint]") == NULL);
        assert(strstr(s, "CHECKPOINT_SUMMARY_SECRET_MARKER") == NULL);
        assert(strstr(s, "[System continuation]") == NULL);
        free(s);
        csilk_json_free(exp);
        printf("[PASS] 8. compacted_history checkpoint filtering\n");
    }

    /* 9. Boundary precedence: timeout exhausted on final iteration beats max_segments */
    {
        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL, .delay_ms = 0});
        mock_push((mock_step_t){.kind = RESP_WRAP_TEXT, .text = "WRAP_TIMEOUT"});

        ai_runtime_context_t ctx;
        ai_runtime_context_init(&ctx);
        ctx.user_id = 1;
        ctx.enable_coding_tools = true;
        ctx.disable_stream = true;
        ctx.auto_continue = true;
        ctx.limits_explicit = true;
        ctx.limits.max_iterations = 1;
        ctx.limits.max_segments = 1;
        ctx.limits.timeout_ms = 20;
        ctx.sandbox_mode = AI_SANDBOX_READ_ONLY;
        ctx.approval_policy = AI_APPROVAL_NEVER;
        snprintf(ctx.workspace_root, sizeof(ctx.workspace_root), "%s", ws);
        snprintf(ctx.provider_id, sizeof(ctx.provider_id), "mock");
        snprintf(ctx.model_name, sizeof(ctx.model_name), "mock-model");
        csilk_json_t* u = csilk_json_object();
        csilk_json_add_string(u, "role", "user");
        csilk_json_add_string(u, "content", "Timeout precedence test");
        csilk_json_array_append(ctx.messages, u);

        ai_runtime_callbacks_t slow_cbs = cbs;
        slow_cbs.on_tool_result = cap_tool_result_sleep;
        cb_cap_t cap = {0};
        ai_runtime_status_t st = ai_runtime_execute_stream(NULL, &ctx, &slow_cbs, &cap);
        assert(st.code == AI_RUNTIME_ERR_OK);
        assert(strcmp(ctx.stats.budget_reason, "timeout") == 0);
        ai_runtime_context_free(&ctx);
        printf("[PASS] 9. Boundary precedence (timeout > max_segments)\n");
    }

    /* 10. auto_continue=false legacy parity & loop_sync on_segment forwarding */
    {
        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL});
        mock_push((mock_step_t){.kind = RESP_WRAP_TEXT, .text = "LEGACY_WRAP"});

        pico_task_limits_cfg_t tcfg = {.auto_continue = false, .max_segments = 5};
        ai_runtime_context_t ctx;
        init_ctx(&ctx, ws, "mock", &tcfg, 1);
        cb_cap_t cap = {0};
        ai_runtime_status_t st = ai_runtime_execute_stream(NULL, &ctx, &cbs, &cap);
        assert(st.code == AI_RUNTIME_ERR_OK);
        assert(strcmp(ctx.stats.budget_reason, "max_turns") == 0);
        assert(cap.seg_calls == 0);
        assert(strstr(g_srv.reqs[1].raw_body, "Max turns reached (1/1)") != NULL);
        ai_runtime_context_free(&ctx);

        /* subagent-style context (no mapping helper applied) stays single-segment */
        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL});
        mock_push((mock_step_t){.kind = RESP_WRAP_TEXT, .text = "SUBAGENT_STYLE_WRAP"});
        init_ctx(&ctx, ws, "mock", NULL, 1);
        memset(&cap, 0, sizeof(cap));
        st = ai_runtime_execute_stream(NULL, &ctx, &cbs, &cap);
        assert(st.code == AI_RUNTIME_ERR_OK);
        assert(ctx.stats.segments_used == 1);
        assert(cap.seg_calls == 0);
        assert(strcmp(ctx.stats.budget_reason, "max_turns") == 0);
        ai_runtime_context_free(&ctx);

        /* loop_sync forwarding */
        mock_reset(false);
        mock_push((mock_step_t){.kind = RESP_TOOL_CALL});
        mock_push((mock_step_t){.kind = RESP_CHECKPOINT_TEXT, .text = "CHECKPOINT_SUMMARY_SECRET_MARKER"});
        mock_push((mock_step_t){.kind = RESP_FINAL_TEXT, .text = "SYNC_FINAL"});
        pico_task_limits_cfg_t tcfg2 = {.auto_continue = true, .max_segments = 2};
        init_ctx(&ctx, ws, "mock", &tcfg2, 1);
        memset(&cap, 0, sizeof(cap));
        ai_runtime_result_t res = ai_runtime_execute_with_callbacks(NULL, &ctx, &cbs, &cap, NULL);
        assert(res.status.code == AI_RUNTIME_ERR_OK);
        assert(cap.seg_calls == 1);
        assert(res.final_content && strstr(res.final_content, "SYNC_FINAL") != NULL);
        assert(strstr(res.final_content, "CHECKPOINT_SUMMARY_SECRET_MARKER") == NULL);
        free(res.final_content);
        ai_runtime_context_free(&ctx);
        printf("[PASS] 10. Legacy parity & loop_sync forwarding\n");
    }

    mock_stop();
    printf("PASS test_auto_continue_runtime\n");
    return 0;
}
