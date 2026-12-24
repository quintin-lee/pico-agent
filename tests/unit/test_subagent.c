#include "cli/exec/coding_cli.h"
#include "cli/config/coding_config.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/context.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/registry.h"
#include "services/ai/ai_tools.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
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
/* Lightweight POSIX TCP mock OpenAI Chat Completions HTTP server             */
/* -------------------------------------------------------------------------- */

typedef struct {
    int             listen_fd;
    int             port;
    pthread_t       thread;
    atomic_bool     stop;
    pthread_mutex_t lock;
    int             req_count;
    char            last_model[128];
    char            last_tools_csv[2048];
    char            last_system_prompt[32768];
    char            last_messages_dump[16384];
    bool            saw_fork_marker;
    bool            saw_steer_marker;
    bool            saw_nested_call;
    bool            saw_wrap_notice;
    bool            saw_wrap_without_tools;
    bool            saw_wrap_think_disabled;
    int             wrap_think_only_attempts;
    int             max_msg_count;
} mock_llm_t;

static mock_llm_t g_mock;

typedef struct {
    pthread_mutex_t lock;
    bool            saw_spawned;
    bool            saw_started;
    bool            saw_tool_call;
    bool            saw_completed;
    bool            saw_closed;
    bool            saw_steered;
    bool            saw_cancelled;
} ev_tracker_t;

static ev_tracker_t g_ev;

typedef struct {
    volatile bool* flag;
    int            delay_ms;
} sa_cancel_trigger_t;

static void*
sa_cancel_trigger_thread(void* raw)
{
    sa_cancel_trigger_t* arg = (sa_cancel_trigger_t*)raw;
    struct timespec      ts = {
        .tv_sec = arg->delay_ms / 1000,
        .tv_nsec = (arg->delay_ms % 1000) * 1000000L,
    };
    nanosleep(&ts, NULL);
    *(arg->flag) = true;
    return NULL;
}

static int64_t
sa_test_mono_ms(void)
{
    struct timespec ts = {0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static void
test_ev_cb(const char*                   event_type,
           const coding_subagent_info_t* info,
           const char*                   detail,
           void*                         udata)
{
    (void)info;
    (void)detail;
    (void)udata;
    if (!event_type) {
        return;
    }
    pthread_mutex_lock(&g_ev.lock);
    if (strcmp(event_type, "spawned") == 0) g_ev.saw_spawned = true;
    else if (strcmp(event_type, "started") == 0) g_ev.saw_started = true;
    else if (strcmp(event_type, "tool_call") == 0) g_ev.saw_tool_call = true;
    else if (strcmp(event_type, "completed") == 0) g_ev.saw_completed = true;
    else if (strcmp(event_type, "closed") == 0) g_ev.saw_closed = true;
    else if (strcmp(event_type, "steered") == 0) g_ev.saw_steered = true;
    else if (strcmp(event_type, "cancelled") == 0) g_ev.saw_cancelled = true;
    pthread_mutex_unlock(&g_ev.lock);
}

static void
write_all_fd(int fd, const char* data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            break;
        }
        sent += (size_t)n;
    }
}

static void
send_chat_json(int fd, const char* body_json)
{
    char hdr[256];
    int  hlen = snprintf(hdr,
                         sizeof(hdr),
                         "HTTP/1.1 200 OK\r\n"
                         "Content-Type: application/json\r\n"
                         "Content-Length: %zu\r\n"
                         "Connection: close\r\n\r\n",
                         strlen(body_json));
    write_all_fd(fd, hdr, (size_t)hlen);
    write_all_fd(fd, body_json, strlen(body_json));
}

static void
send_text_completion(int fd, const char* text)
{
    csilk_json_t* root = csilk_json_object();
    csilk_json_add_string(root, "id", "chatcmpl-mock");
    csilk_json_add_string(root, "object", "chat.completion");
    csilk_json_add_string(root, "model", "mock-model");
    csilk_json_t* choices = csilk_json_array();
    csilk_json_t* ch = csilk_json_object();
    csilk_json_add_int(ch, "index", 0);
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "role", "assistant");
    csilk_json_add_string(msg, "content", text ? text : "");
    csilk_json_add_object(ch, "message", msg);
    csilk_json_add_string(ch, "finish_reason", "stop");
    csilk_json_array_append(choices, ch);
    csilk_json_add_array(root, "choices", choices);
    csilk_json_t* usage = csilk_json_object();
    csilk_json_add_int(usage, "prompt_tokens", 12);
    csilk_json_add_int(usage, "completion_tokens", 8);
    csilk_json_add_int(usage, "total_tokens", 20);
    csilk_json_add_object(root, "usage", usage);
    char* s = csilk_json_serialize(root, NULL);
    csilk_json_free(root);
    if (s) {
        send_chat_json(fd, s);
        free(s);
    }
}

static void
send_thinking_only_completion(int fd, const char* reasoning)
{
    csilk_json_t* root = csilk_json_object();
    csilk_json_add_string(root, "id", "chatcmpl-mock-think");
    csilk_json_add_string(root, "object", "chat.completion");
    csilk_json_add_string(root, "model", "mock-model");
    csilk_json_t* choices = csilk_json_array();
    csilk_json_t* ch = csilk_json_object();
    csilk_json_add_int(ch, "index", 0);
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "role", "assistant");
    csilk_json_add_string(msg, "content", "");
    csilk_json_add_string(msg, "reasoning_content", reasoning ? reasoning : "thinking...");
    csilk_json_add_object(ch, "message", msg);
    csilk_json_add_string(ch, "finish_reason", "stop");
    csilk_json_array_append(choices, ch);
    csilk_json_add_array(root, "choices", choices);
    csilk_json_t* usage = csilk_json_object();
    csilk_json_add_int(usage, "prompt_tokens", 12);
    csilk_json_add_int(usage, "completion_tokens", 8);
    csilk_json_add_int(usage, "total_tokens", 20);
    csilk_json_add_object(root, "usage", usage);
    char* s = csilk_json_serialize(root, NULL);
    csilk_json_free(root);
    if (s) {
        send_chat_json(fd, s);
        free(s);
    }
}

static void
send_tool_call_completion(int fd, const char* call_id, const char* tool_name, const char* args_json)
{
    csilk_json_t* root = csilk_json_object();
    csilk_json_add_string(root, "id", "chatcmpl-mock-tc");
    csilk_json_add_string(root, "object", "chat.completion");
    csilk_json_add_string(root, "model", "mock-model");
    csilk_json_t* choices = csilk_json_array();
    csilk_json_t* ch = csilk_json_object();
    csilk_json_add_int(ch, "index", 0);
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "role", "assistant");
    csilk_json_add_string(msg, "content", "");
    csilk_json_t* tcs = csilk_json_array();
    csilk_json_t* tc = csilk_json_object();
    csilk_json_add_string(tc, "id", call_id);
    csilk_json_add_string(tc, "type", "function");
    csilk_json_t* fn = csilk_json_object();
    csilk_json_add_string(fn, "name", tool_name);
    csilk_json_add_string(fn, "arguments", args_json);
    csilk_json_add_object(tc, "function", fn);
    csilk_json_array_append(tcs, tc);
    csilk_json_add_array(msg, "tool_calls", tcs);
    csilk_json_add_object(ch, "message", msg);
    csilk_json_add_string(ch, "finish_reason", "tool_calls");
    csilk_json_array_append(choices, ch);
    csilk_json_add_array(root, "choices", choices);
    csilk_json_t* usage = csilk_json_object();
    csilk_json_add_int(usage, "prompt_tokens", 10);
    csilk_json_add_int(usage, "completion_tokens", 5);
    csilk_json_add_int(usage, "total_tokens", 15);
    csilk_json_add_object(root, "usage", usage);
    char* s = csilk_json_serialize(root, NULL);
    csilk_json_free(root);
    if (s) {
        send_chat_json(fd, s);
        free(s);
    }
}

static bool
read_http_request(int fd, char** out_body)
{
    *out_body = NULL;
    size_t cap = 65536;
    size_t len = 0;
    char*  buf = (char*)malloc(cap);
    if (!buf) {
        return false;
    }
    size_t header_end = 0;
    size_t content_len = 0;
    for (;;) {
        if (len + 4096 >= cap) {
            cap *= 2;
            if (cap > 4 * 1024 * 1024) {
                free(buf);
                return false;
            }
            char* nb = (char*)realloc(buf, cap);
            if (!nb) {
                free(buf);
                return false;
            }
            buf = nb;
        }
        ssize_t n = recv(fd, buf + len, 4096, 0);
        if (n <= 0) {
            break;
        }
        len += (size_t)n;
        buf[len] = '\0';
        if (header_end == 0) {
            char* he = strstr(buf, "\r\n\r\n");
            if (he) {
                header_end = (size_t)(he - buf) + 4;
                char* cl = strcasestr(buf, "Content-Length:");
                if (cl && cl < he) {
                    content_len = (size_t)strtoul(cl + 15, NULL, 10);
                }
            }
        }
        if (header_end > 0 && len >= header_end + content_len) {
            break;
        }
    }
    if (header_end == 0) {
        free(buf);
        return false;
    }
    char* body = strdup(buf + header_end);
    free(buf);
    *out_body = body;
    return body != NULL;
}

static void*
handle_client_conn(void* arg)
{
    int   cfd = (int)(intptr_t)arg;
    char* body = NULL;
    if (!read_http_request(cfd, &body)) {
        close(cfd);
        return NULL;
    }

    csilk_json_t* req = csilk_json_parse(body);
    free(body);
    if (!req || !csilk_json_is_object(req)) {
        csilk_json_free(req);
        send_text_completion(cfd, "BAD_JSON");
        close(cfd);
        return NULL;
    }

    const char*         model = csilk_json_get_string(req, "model");
    const csilk_json_t* msgs = csilk_json_get_array(req, "messages");
    const csilk_json_t* tools = csilk_json_get_array(req, "tools");

    char   tools_csv[2048] = {0};
    size_t tpos = 0;
    if (tools && csilk_json_is_array(tools)) {
        size_t tn = csilk_json_array_size(tools);
        for (size_t i = 0; i < tn; i++) {
            const csilk_json_t* t = csilk_json_array_get(tools, i);
            const csilk_json_t* fn = t ? csilk_json_get_object(t, "function") : NULL;
            const char*         nm = fn ? csilk_json_get_string(fn, "name") : NULL;
            if (nm && nm[0]) {
                tpos += (size_t)snprintf(tools_csv + tpos,
                                         sizeof(tools_csv) - tpos,
                                         "%s%s",
                                         tpos > 0 ? "," : "",
                                         nm);
            }
        }
    }

    size_t mcnt = (msgs && csilk_json_is_array(msgs)) ? csilk_json_array_size(msgs) : 0;
    int    tool_msg_cnt = 0;
    int    user_msg_cnt = 0;
    char   first_user[1024] = {0};
    char   last_user[1024] = {0};
    char   last_tool[1024] = {0};
    char   sys_prompt[32768] = {0};
    char   all_users[4096] = {0};
    size_t aupos = 0;
    for (size_t i = 0; i < mcnt; i++) {
        const csilk_json_t* m = csilk_json_array_get(msgs, i);
        const char*         role = m ? csilk_json_get_string(m, "role") : NULL;
        const char*         content = m ? csilk_json_get_string(m, "content") : NULL;
        if (!role) {
            continue;
        }
        if (strcmp(role, "system") == 0 && content && !sys_prompt[0]) {
            snprintf(sys_prompt, sizeof(sys_prompt), "%s", content);
        } else if (strcmp(role, "tool") == 0) {
            tool_msg_cnt++;
            snprintf(last_tool, sizeof(last_tool), "%s", content ? content : "");
        } else if (strcmp(role, "user") == 0) {
            user_msg_cnt++;
            if (!first_user[0] && content) {
                snprintf(first_user, sizeof(first_user), "%s", content);
            }
            if (content) {
                snprintf(last_user, sizeof(last_user), "%s", content);
                aupos += (size_t)snprintf(
                    all_users + aupos, sizeof(all_users) - aupos, "%s\n", content);
            }
        }
    }

    pthread_mutex_lock(&g_mock.lock);
    g_mock.req_count++;
    snprintf(g_mock.last_model, sizeof(g_mock.last_model), "%s", model ? model : "");
    snprintf(g_mock.last_tools_csv, sizeof(g_mock.last_tools_csv), "%s", tools_csv);
    snprintf(g_mock.last_system_prompt, sizeof(g_mock.last_system_prompt), "%s", sys_prompt);
    snprintf(g_mock.last_messages_dump, sizeof(g_mock.last_messages_dump), "%s", all_users);
    if ((int)mcnt > g_mock.max_msg_count) {
        g_mock.max_msg_count = (int)mcnt;
    }
    if (strstr(all_users, "FORK_MARKER_XYZ") != NULL) {
        g_mock.saw_fork_marker = true;
    }
    if (strstr(all_users, "STEER_DIRECTIVE_99") != NULL) {
        g_mock.saw_steer_marker = true;
    }
    if (strstr(all_users, "NESTED_CHILD_OK") != NULL) {
        g_mock.saw_nested_call = true;
    }
    pthread_mutex_unlock(&g_mock.lock);

    /* Route behavior by task markers */
    if (strstr(all_users, "SCENARIO_READ_FILE") != NULL) {
        if (tool_msg_cnt == 0) {
            send_tool_call_completion(cfd, "call_rf_1", "read_file", "{\"path\":\"hello.txt\"}");
        } else {
            char reply[1200];
            snprintf(reply, sizeof(reply), "SYNC_READ_OK: %.900s", last_tool);
            send_text_completion(cfd, reply);
        }
    } else if (strstr(all_users, "SCENARIO_SLOW_CANCEL") != NULL) {
        usleep(250000);
        send_tool_call_completion(cfd, "call_slow_1", "list_dir", "{\"path\":\".\"}");
    } else if (strstr(all_users, "SCENARIO_STEER") != NULL) {
        if (tool_msg_cnt == 0) {
            usleep(200000);
            send_tool_call_completion(cfd, "call_st_1", "list_dir", "{\"path\":\".\"}");
        } else if (strstr(all_users, "STEER_DIRECTIVE_99") != NULL) {
            send_text_completion(cfd, "STEER_RECEIVED_OK");
        } else {
            send_text_completion(cfd, "STEER_MISSED");
        }
    } else if (strstr(all_users, "SCENARIO_SLEEP_FAST") != NULL) {
        usleep(40000);
        send_text_completion(cfd, "FAST_DONE");
    } else if (strstr(all_users, "SCENARIO_SLEEP_MED") != NULL) {
        usleep(180000);
        send_text_completion(cfd, "MED_DONE");
    } else if (strstr(all_users, "SCENARIO_SLEEP_SLOW") != NULL) {
        usleep(320000);
        send_text_completion(cfd, "SLOW_DONE");
    } else if (strstr(all_users, "SCENARIO_MULTITURN") != NULL) {
        char reply[256];
        snprintf(reply,
                 sizeof(reply),
                 "MT_REPLY user_msgs=%d last=%.80s",
                 user_msg_cnt,
                 last_user);
        send_text_completion(cfd, reply);
    } else if (strstr(all_users, "SCENARIO_NEST_PARENT") != NULL) {
        if (tool_msg_cnt == 0) {
            send_tool_call_completion(
                cfd,
                "call_nest_1",
                "delegate_task",
                "{\"task\":\"NESTED_CHILD_OK\",\"role\":\"explorer\"}");
        } else {
            char reply[1200];
            snprintf(reply, sizeof(reply), "PARENT_GOT_NEST: %.900s", last_tool);
            send_text_completion(cfd, reply);
        }
    } else if (strstr(all_users, "NESTED_CHILD_OK") != NULL) {
        send_text_completion(cfd, "NESTED_CHILD_DONE");
    } else if (strstr(all_users, "SCENARIO_TOOLS_CHECK") != NULL) {
        char reply[2200];
        snprintf(reply, sizeof(reply), "TOOLS=%s MODEL=%s", tools_csv, model ? model : "");
        send_text_completion(cfd, reply);
    } else if (strstr(all_users, "SCENARIO_FORK_CHECK") != NULL) {
        bool has_fork = (strstr(all_users, "FORK_MARKER_XYZ") != NULL);
        send_text_completion(cfd, has_fork ? "FORK_OK" : "FORK_MISSING");
    } else if (strstr(all_users, "SCENARIO_HOLD_CONC") != NULL) {
        usleep(350000);
        send_text_completion(cfd, "HOLD_DONE");
    } else if (strstr(all_users, "BUDGET_WRAP_THINK_ONLY_TEST") != NULL) {
        bool has_wrap_notice = (strstr(all_users, "[Runtime notice] Execution limit reached") != NULL);
        if (has_wrap_notice) {
            const csilk_json_t* ctk = csilk_json_get_object(req, "chat_template_kwargs");
            const csilk_json_t* et = ctk ? csilk_json_get(ctk, "enable_thinking") : NULL;
            bool think_disabled = (et && csilk_json_is_bool(et) && !csilk_json_bool_value(et));
            pthread_mutex_lock(&g_mock.lock);
            g_mock.saw_wrap_notice = true;
            if (!tools || csilk_json_array_size(tools) == 0) {
                g_mock.saw_wrap_without_tools = true;
            }
            if (think_disabled) {
                g_mock.saw_wrap_think_disabled = true;
            }
            g_mock.wrap_think_only_attempts++;
            int attempt = g_mock.wrap_think_only_attempts;
            pthread_mutex_unlock(&g_mock.lock);
            if (attempt == 1 && !think_disabled) {
                send_thinking_only_completion(cfd, "still planning before summarizing");
            } else if (think_disabled) {
                send_text_completion(cfd, "BUDGET_WRAP_THINK_RECOVERED");
            } else {
                send_text_completion(cfd, "UNEXPECTED_WRAP_STATE");
            }
        } else {
            char cid[32];
            snprintf(cid, sizeof(cid), "call_bw_t_%d", tool_msg_cnt + 1);
            char args[64];
            snprintf(args, sizeof(args), "{\"path\":\".\",\"offset\":%d}", tool_msg_cnt + 1);
            send_tool_call_completion(cfd, cid, "list_dir", args);
        }
    } else if (strstr(all_users, "STALL_CANCEL_TEST") != NULL) {
        for (int si = 0; si < 100; si++) {
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 100000000L};
            nanosleep(&ts, NULL);
        }
        send_text_completion(cfd, "STALL_FINISHED_TOO_LATE");
    } else if (strstr(all_users, "BUDGET_WRAP_TEST") != NULL) {
        bool has_wrap_notice = (strstr(all_users, "[Runtime notice] Execution limit reached") != NULL);
        if (has_wrap_notice) {
            pthread_mutex_lock(&g_mock.lock);
            g_mock.saw_wrap_notice = true;
            if (!tools || csilk_json_array_size(tools) == 0) {
                g_mock.saw_wrap_without_tools = true;
            }
            pthread_mutex_unlock(&g_mock.lock);
            send_text_completion(cfd, "BUDGET_WRAP_SUMMARY_OK");
        } else {
            char cid[32];
            snprintf(cid, sizeof(cid), "call_bw_%d", tool_msg_cnt + 1);
            char args[64];
            snprintf(args, sizeof(args), "{\"path\":\".\",\"offset\":%d}", tool_msg_cnt + 1);
            send_tool_call_completion(cfd, cid, "list_dir", args);
        }
    } else {
        send_text_completion(cfd, "MOCK_OK");
    }

    csilk_json_free(req);
    close(cfd);
    return NULL;
}

static void*
mock_accept_thread(void* arg)
{
    (void)arg;
    while (!atomic_load(&g_mock.stop)) {
        struct sockaddr_in cli;
        socklen_t          clen = sizeof(cli);
        int                cfd = accept(g_mock.listen_fd, (struct sockaddr*)&cli, &clen);
        if (cfd < 0) {
            if (atomic_load(&g_mock.stop)) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        pthread_t th;
        if (pthread_create(&th, NULL, handle_client_conn, (void*)(intptr_t)cfd) == 0) {
            pthread_detach(th);
        } else {
            handle_client_conn((void*)(intptr_t)cfd);
        }
    }
    return NULL;
}

static void
mock_start(void)
{
    memset(&g_mock, 0, sizeof(g_mock));
    pthread_mutex_init(&g_mock.lock, NULL);
    atomic_init(&g_mock.stop, false);

    g_mock.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(g_mock.listen_fd >= 0);
    int yes = 1;
    setsockopt(g_mock.listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(g_mock.listen_fd, (struct sockaddr*)&addr, sizeof(addr)) == 0);
    assert(listen(g_mock.listen_fd, 32) == 0);

    socklen_t alen = sizeof(addr);
    assert(getsockname(g_mock.listen_fd, (struct sockaddr*)&addr, &alen) == 0);
    g_mock.port = ntohs(addr.sin_port);
    assert(pthread_create(&g_mock.thread, NULL, mock_accept_thread, NULL) == 0);
}

static void
mock_stop(void)
{
    atomic_store(&g_mock.stop, true);
    shutdown(g_mock.listen_fd, SHUT_RDWR);
    close(g_mock.listen_fd);
    pthread_join(g_mock.thread, NULL);
    pthread_mutex_destroy(&g_mock.lock);
}

static void
write_file_text(const char* path, const char* content)
{
    FILE* f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(content, 1, strlen(content), f) == strlen(content));
    fclose(f);
}

static void
mkdir_local(const char* path)
{
    mkdir(path, 0755);
}

int
main(void)
{
    char tmpl[] = "/tmp/pico-test-subagent-XXXXXX";
    char* root = mkdtemp(tmpl);
    assert(root != NULL);

    char home[128], ws[128], sub_dir[256], cfg_path[256], hello_path[256];
    char ws_agents[512], home_agents[256], ws_cfg_dir[256], ws_toml[512];
    snprintf(home, sizeof(home), "%s/home", root);
    snprintf(ws, sizeof(ws), "%s/ws", root);
    snprintf(sub_dir, sizeof(sub_dir), "%s/sub", ws);
    snprintf(ws_cfg_dir, sizeof(ws_cfg_dir), "%s/.pico-agent", ws);
    snprintf(ws_agents, sizeof(ws_agents), "%s/agents", ws_cfg_dir);
    snprintf(home_agents, sizeof(home_agents), "%s/agents", home);
    snprintf(cfg_path, sizeof(cfg_path), "%s/ai.json", root);
    snprintf(hello_path, sizeof(hello_path), "%s/hello.txt", ws);
    snprintf(ws_toml, sizeof(ws_toml), "%s/config.toml", ws_cfg_dir);

    mkdir_local(home);
    mkdir_local(ws);
    mkdir_local(sub_dir);
    mkdir_local(ws_cfg_dir);
    mkdir_local(ws_agents);
    mkdir_local(home_agents);
    write_file_text(hello_path, "HELLO_FROM_SUBAGENT_FILE_42\n");

    setenv("PICO_AGENT_HOME", home, 1);
    setenv("HOME", home, 1);
    setenv("PICO_AGENT_AI_ALLOW_LOCAL", "1", 1);

    mock_start();

    char ai_cfg[1024];
    snprintf(ai_cfg,
             sizeof(ai_cfg),
             "{\n"
             "  \"providers\": [\n"
             "    {\n"
             "      \"id\": \"mock\",\n"
             "      \"name\": \"Mock\",\n"
             "      \"driver\": \"openai\",\n"
             "      \"api_key\": \"sk-mock\",\n"
             "      \"base_url\": \"http://127.0.0.1:%d/v1\",\n"
             "      \"models\": [\"parent-model\", \"custom-agent-model\"]\n"
             "    }\n"
             "  ],\n"
             "  \"default_provider\": \"mock\",\n"
             "  \"default_model\": \"parent-model\",\n"
             "  \"context_size\": 20\n"
             "}\n",
             g_mock.port);
    write_file_text(cfg_path, ai_cfg);

    char init_err[256] = {0};
    assert(pico_local_runtime_init(cfg_path, init_err, sizeof(init_err)) == 0);
    memset(&g_ev, 0, sizeof(g_ev));
    pthread_mutex_init(&g_ev.lock, NULL);
    coding_subagent_set_event_callback(test_ev_cb, NULL);

    /* 1. Custom agent definitions, precedence override, model priority & trust clamping */
    {
        char user_def[600], ws_def[600];
        snprintf(user_def, sizeof(user_def), "%s/auditor.md", home_agents);
        snprintf(ws_def, sizeof(ws_def), "%s/auditor.md", ws_agents);
        write_file_text(user_def,
                        "---\nname: auditor\ndescription: User auditor\nmode: read-only\n---\nUSER_PROMPT\n");
        write_file_text(ws_def,
                        "---\n"
                        "name: auditor\n"
                        "description: Workspace auditor\n"
                        "mode: workspace-write\n"
                        "model: custom-agent-model\n"
                        "reasoning_effort: high\n"
                        "max_turns: 6\n"
                        "tools: read_file,list_dir\n"
                        "disallowed_tools: shell_exec\n"
                        "---\n"
                        "WORKSPACE_AUDITOR_PROMPT\n");

        /* Untrusted workspace must clamp workspace-write definition to read-only */
        char terr[128] = {0};
        assert(pico_coding_config_set_trust(ws, false, terr, sizeof(terr)) == 0);
        coding_subagent_def_t def;
        assert(coding_subagent_find_def(ws, "auditor", &def));
        assert(strcmp(def.source, "workspace") == 0);
        assert(strcmp(def.description, "Workspace auditor") == 0);
        assert(strcmp(def.model, "custom-agent-model") == 0);
        assert(strcmp(def.reasoning_effort, "high") == 0);
        assert(def.max_turns == 6);
        assert(strcmp(def.tools, "read_file,list_dir") == 0);
        assert(strcmp(def.disallowed_tools, "shell_exec") == 0);
        assert(strcmp(def.system_prompt, "WORKSPACE_AUDITOR_PROMPT") == 0);
        assert(def.mode == AI_SANDBOX_READ_ONLY);

        /* Trusted workspace allows workspace-write on definition */
        assert(pico_coding_config_set_trust(ws, true, terr, sizeof(terr)) == 0);
        assert(coding_subagent_find_def(ws, "auditor", &def));
        assert(def.mode == AI_SANDBOX_WORKSPACE_WRITE);

        /* coding_subagent_create_def_file */
        char created_path[PATH_MAX] = {0};
        char cerr[256] = {0};
        assert(coding_subagent_create_def_file(ws,
                                               true,
                                               "helper_bot",
                                               "Helper agent",
                                               AI_SANDBOX_READ_ONLY,
                                               created_path,
                                               sizeof(created_path),
                                               cerr,
                                               sizeof(cerr)) == 0);
        assert(access(created_path, R_OK) == 0);
        assert(coding_subagent_find_def(ws, "helper_bot", &def));
        printf("[PASS] 1. Definition discovery, override, frontmatter & trust clamping\n");
    }

    ai_tool_context_t* ctx = ai_tool_context_create(NULL, 1, 0, NULL);
    assert(ctx != NULL);
    snprintf(ctx->workspace_root, sizeof(ctx->workspace_root), "%s", ws);
    snprintf(ctx->provider_id, sizeof(ctx->provider_id), "mock");
    snprintf(ctx->model_name, sizeof(ctx->model_name), "parent-model");
    ctx->sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;
    ctx->approval_policy = AI_APPROVAL_ON_REQUEST;

    /* 2. Synchronous delegate_task E2E with read_file tool call */
    {
        char* r = ai_tool_dispatch(ctx,
                                   "delegate_task",
                                   "{\"task\":\"SCENARIO_READ_FILE inspect hello.txt\",\"role\":\"explorer\"}");
        assert(r != NULL);
        csilk_json_t* o = csilk_json_parse(r);
        if (!o || !csilk_json_as_bool(csilk_json_get(o, "ok"), false)) {
            fprintf(stderr, "Scenario 2 failed: %s\n", r);
        }
        assert(o && csilk_json_as_bool(csilk_json_get(o, "ok"), false));
        assert(csilk_json_get_string(o, "agent_id") && csilk_json_get_string(o, "agent_id")[0]);
        assert(strstr(csilk_json_get_string(o, "summary"), "HELLO_FROM_SUBAGENT_FILE_42") != NULL);
        assert(csilk_json_int_value(csilk_json_get(o, "iterations")) >= 1);
        assert(csilk_json_int_value(csilk_json_get(o, "tool_calls")) >= 1);
        assert(csilk_json_int_value(csilk_json_get(o, "total_tokens")) > 0);
        csilk_json_free(o);
        free(r);
        printf("[PASS] 2. Synchronous delegate_task E2E with read_file tool call\n");
    }

    /* 3. Async parallel spawn_agent (3 concurrent) + list_agents + wait_agent */
    {
        coding_subagent_set_limits(4, 1, 10);
        char* r1 = ai_tool_dispatch(ctx, "spawn_agent", "{\"task\":\"SCENARIO_SLEEP_FAST\",\"role\":\"explorer\"}");
        char* r2 = ai_tool_dispatch(ctx, "spawn_agent", "{\"task\":\"SCENARIO_SLEEP_MED\",\"role\":\"explorer\"}");
        char* r3 = ai_tool_dispatch(ctx, "spawn_agent", "{\"task\":\"SCENARIO_SLEEP_SLOW\",\"role\":\"explorer\"}");
        csilk_json_t* o1 = csilk_json_parse(r1);
        csilk_json_t* o2 = csilk_json_parse(r2);
        csilk_json_t* o3 = csilk_json_parse(r3);
        assert(o1 && csilk_json_as_bool(csilk_json_get(o1, "ok"), false));
        assert(o2 && csilk_json_as_bool(csilk_json_get(o2, "ok"), false));
        assert(o3 && csilk_json_as_bool(csilk_json_get(o3, "ok"), false));
        const char* id1 = csilk_json_get_string(o1, "agent_id");
        const char* id2 = csilk_json_get_string(o2, "agent_id");
        const char* id3 = csilk_json_get_string(o3, "agent_id");

        char* rl = ai_tool_dispatch(ctx, "list_agents", "{\"include_defs\":true}");
        csilk_json_t* ol = csilk_json_parse(rl);
        assert(ol && csilk_json_as_bool(csilk_json_get(ol, "ok"), false));
        assert(csilk_json_array_size(csilk_json_get_array(ol, "agents")) >= 3);
        assert(csilk_json_array_size(csilk_json_get_array(ol, "defs")) >= 4);
        csilk_json_free(ol);
        free(rl);

        char wa_args[256];
        snprintf(wa_args,
                 sizeof(wa_args),
                 "{\"agent_ids\":[\"%s\",\"%s\",\"%s\"],\"wait_all\":false,\"timeout_ms\":5000}",
                 id1, id2, id3);
        char* rw_any = ai_tool_dispatch(ctx, "wait_agent", wa_args);
        csilk_json_t* ow_any = csilk_json_parse(rw_any);
        assert(ow_any && csilk_json_as_bool(csilk_json_get(ow_any, "ok"), false));
        assert(!csilk_json_as_bool(csilk_json_get(ow_any, "timed_out"), true));
        csilk_json_free(ow_any);
        free(rw_any);

        snprintf(wa_args,
                 sizeof(wa_args),
                 "{\"agent_ids\":[\"%s\",\"%s\",\"%s\"],\"wait_all\":true,\"timeout_ms\":5000}",
                 id1, id2, id3);
        char* rw_all = ai_tool_dispatch(ctx, "wait_agent", wa_args);
        csilk_json_t* ow_all = csilk_json_parse(rw_all);
        assert(ow_all && csilk_json_as_bool(csilk_json_get(ow_all, "ok"), false));
        assert(!csilk_json_as_bool(csilk_json_get(ow_all, "timed_out"), true));
        csilk_json_t* arr = csilk_json_get_array(ow_all, "agents");
        assert(arr && csilk_json_array_size(arr) == 3);
        for (size_t i = 0; i < 3; i++) {
            const csilk_json_t* a = csilk_json_array_get(arr, i);
            assert(strcmp(csilk_json_get_string(a, "status"), "completed") == 0);
        }
        csilk_json_free(ow_all);
        free(rw_all);
        csilk_json_free(o1); csilk_json_free(o2); csilk_json_free(o3);
        free(r1); free(r2); free(r3);
        printf("[PASS] 3. Async parallel spawn_agent + list_agents + wait_agent\n");
    }

    /* 4. Multi-turn send_to_agent preserves history */
    {
        char* rs = ai_tool_dispatch(ctx, "spawn_agent", "{\"task\":\"SCENARIO_MULTITURN first\",\"background\":false}");
        csilk_json_t* os = csilk_json_parse(rs);
        assert(os && csilk_json_as_bool(csilk_json_get(os, "ok"), false));
        char aid[32];
        snprintf(aid, sizeof(aid), "%s", csilk_json_get_string(os, "agent_id"));
        csilk_json_free(os);
        free(rs);

        char sargs[256];
        snprintf(sargs, sizeof(sargs), "{\"agent_id\":\"%s\",\"message\":\"follow_up_turn_2\",\"wait\":true}", aid);
        char* r2 = ai_tool_dispatch(ctx, "send_to_agent", sargs);
        csilk_json_t* o2 = csilk_json_parse(r2);
        assert(o2 && csilk_json_as_bool(csilk_json_get(o2, "ok"), false));
        assert(csilk_json_int_value(csilk_json_get(o2, "turns_completed")) == 2);
        assert(strstr(csilk_json_get_string(o2, "summary"), "user_msgs=2") != NULL);
        assert(strstr(csilk_json_get_string(o2, "summary"), "follow_up_turn_2") != NULL);
        csilk_json_free(o2);
        free(r2);
        printf("[PASS] 4. Multi-turn send_to_agent conversation continuity\n");
    }

    /* 5. Mid-turn steering via send_to_agent while RUNNING */
    {
        char* rs = ai_tool_dispatch(ctx, "spawn_agent", "{\"task\":\"SCENARIO_STEER run\",\"role\":\"explorer\",\"background\":true}");
        csilk_json_t* os = csilk_json_parse(rs);
        assert(os && csilk_json_as_bool(csilk_json_get(os, "ok"), false));
        char aid[32];
        snprintf(aid, sizeof(aid), "%s", csilk_json_get_string(os, "agent_id"));
        csilk_json_free(os);
        free(rs);

        usleep(40000);
        char sargs[256];
        snprintf(sargs, sizeof(sargs), "{\"agent_id\":\"%s\",\"message\":\"STEER_DIRECTIVE_99\",\"wait\":true,\"timeout_ms\":5000}", aid);
        char* rm = ai_tool_dispatch(ctx, "send_to_agent", sargs);
        csilk_json_t* om = csilk_json_parse(rm);
        assert(om && csilk_json_as_bool(csilk_json_get(om, "ok"), false));
        assert(csilk_json_as_bool(csilk_json_get(om, "steered"), false));
        assert(strstr(csilk_json_get_string(om, "summary"), "STEER_RECEIVED_OK") != NULL);
        csilk_json_free(om);
        free(rm);
        printf("[PASS] 5. Mid-turn steering delivered via on_steer_poll\n");
    }

    /* 6. Cooperative cancellation & cleanup */
    {
        char* rs = ai_tool_dispatch(ctx, "spawn_agent", "{\"task\":\"SCENARIO_SLOW_CANCEL loop\",\"role\":\"explorer\",\"background\":true}");
        csilk_json_t* os = csilk_json_parse(rs);
        assert(os && csilk_json_as_bool(csilk_json_get(os, "ok"), false));
        char aid[32];
        snprintf(aid, sizeof(aid), "%s", csilk_json_get_string(os, "agent_id"));
        csilk_json_free(os);
        free(rs);

        usleep(60000);
        char cargs[128];
        snprintf(cargs, sizeof(cargs), "{\"agent_id\":\"%s\",\"cancel_only\":true}", aid);
        char* rc = ai_tool_dispatch(ctx, "close_agent", cargs);
        assert(rc && strstr(rc, "\"cancelled\"") != NULL);
        free(rc);

        char wargs[128];
        snprintf(wargs, sizeof(wargs), "{\"agent_id\":\"%s\",\"timeout_ms\":5000}", aid);
        char* rw = ai_tool_dispatch(ctx, "wait_agent", wargs);
        csilk_json_t* ow = csilk_json_parse(rw);
        assert(ow && strcmp(csilk_json_get_string(csilk_json_array_get(csilk_json_get_array(ow, "agents"), 0), "status"), "cancelled") == 0);
        csilk_json_free(ow);
        free(rw);

        snprintf(cargs, sizeof(cargs), "{\"agent_id\":\"%s\"}", aid);
        char* rrm = ai_tool_dispatch(ctx, "close_agent", cargs);
        assert(rrm && strstr(rrm, "\"closed\"") != NULL);
        free(rrm);

        char* rall = ai_tool_dispatch(ctx, "close_agent", "{\"agent_id\":\"all\"}");
        assert(rall && strstr(rall, "\"ok\":true") != NULL);
        free(rall);
        printf("[PASS] 6. Cooperative cancellation & close_agent cleanup\n");
    }

    /* 7. Depth & concurrency limits */
    {
        coding_subagent_set_limits(4, 1, 10);
        ctx->subagent_depth = 1;
        char* rdep = ai_tool_dispatch(ctx, "spawn_agent", "{\"task\":\"noop\"}");
        assert(rdep && strstr(rdep, "subagent_depth_limit") != NULL);
        free(rdep);
        ctx->subagent_depth = 0;

        /* max_depth=2 allows depth-1 parent to invoke nested child */
        coding_subagent_set_limits(4, 2, 10);
        char* rnest = ai_tool_dispatch(ctx, "delegate_task", "{\"task\":\"SCENARIO_NEST_PARENT\",\"role\":\"default\"}");
        csilk_json_t* onest = csilk_json_parse(rnest);
        assert(onest && csilk_json_as_bool(csilk_json_get(onest, "ok"), false));
        assert(strstr(csilk_json_get_string(onest, "summary"), "NESTED_CHILD_DONE") != NULL);
        csilk_json_free(onest);
        free(rnest);
        coding_subagent_shutdown_all();

        /* max_concurrent=2 rejects 3rd simultaneous running agent */
        coding_subagent_set_limits(2, 1, 10);
        char* c1 = ai_tool_dispatch(ctx, "spawn_agent", "{\"task\":\"SCENARIO_HOLD_CONC 1\",\"background\":true}");
        char* c2 = ai_tool_dispatch(ctx, "spawn_agent", "{\"task\":\"SCENARIO_HOLD_CONC 2\",\"background\":true}");
        char* c3 = ai_tool_dispatch(ctx, "spawn_agent", "{\"task\":\"SCENARIO_HOLD_CONC 3\",\"background\":true}");
        assert(c1 && strstr(c1, "\"ok\":true") != NULL);
        assert(c2 && strstr(c2, "\"ok\":true") != NULL);
        assert(c3 && strstr(c3, "subagent_concurrency_limit") != NULL);
        free(c1); free(c2); free(c3);
        coding_subagent_shutdown_all();
        coding_subagent_set_limits(0, 0, 0); /* Reset to defaults */
        printf("[PASS] 7. Depth & concurrency limits + reset to defaults\n");
    }

    /* 8. Tool filtering, custom model priority, cwd traversal guard & write downgrade */
    {
        /* explorer omits apply_patch, request_user_input, spawn_agent */
        char* re = ai_tool_dispatch(ctx, "delegate_task", "{\"task\":\"SCENARIO_TOOLS_CHECK\",\"role\":\"explorer\"}");
        csilk_json_t* oe = csilk_json_parse(re);
        assert(oe && csilk_json_as_bool(csilk_json_get(oe, "ok"), false));
        const char* esum = csilk_json_get_string(oe, "summary");
        assert(strstr(esum, "read_file") != NULL);
        assert(strstr(esum, "apply_patch") == NULL);
        assert(strstr(esum, "request_user_input") == NULL);
        assert(strstr(esum, "spawn_agent") == NULL);
        csilk_json_free(oe);
        free(re);

        /* custom auditor definition overrides parent-model with custom-agent-model and filters tools */
        char* ra = ai_tool_dispatch(ctx, "delegate_task", "{\"task\":\"SCENARIO_TOOLS_CHECK\",\"role\":\"auditor\"}");
        csilk_json_t* oa = csilk_json_parse(ra);
        assert(oa && csilk_json_as_bool(csilk_json_get(oa, "ok"), false));
        const char* asum = csilk_json_get_string(oa, "summary");
        assert(strstr(asum, "MODEL=custom-agent-model") != NULL);
        assert(strstr(asum, "read_file") != NULL);
        assert(strstr(asum, "shell_exec") == NULL);
        csilk_json_free(oa);
        free(ra);

        /* cwd path traversal rejected */
        char* rbad = ai_tool_dispatch(ctx, "spawn_agent", "{\"task\":\"noop\",\"cwd\":\"../../etc\"}");
        assert(rbad && strstr(rbad, "invalid cwd") != NULL);
        free(rbad);

        /* valid relative cwd accepted */
        char* rgood = ai_tool_dispatch(ctx, "delegate_task", "{\"task\":\"ok\",\"cwd\":\"sub\"}");
        assert(rgood && strstr(rgood, "\"ok\":true") != NULL);
        free(rgood);

        /* workspace-write downgraded when approval != never */
        ctx->approval_policy = AI_APPROVAL_ON_REQUEST;
        char* rdw = ai_tool_dispatch(ctx, "delegate_task", "{\"task\":\"ok\",\"role\":\"worker\",\"mode\":\"workspace-write\"}");
        csilk_json_t* odw = csilk_json_parse(rdw);
        assert(odw && strcmp(csilk_json_get_string(odw, "mode"), "read-only") == 0);
        assert(csilk_json_as_bool(csilk_json_get(odw, "downgraded"), false));
        csilk_json_free(odw);
        free(rdw);

        /* workspace-write allowed when parent is workspace-write + approval never */
        ctx->approval_policy = AI_APPROVAL_NEVER;
        char* rww = ai_tool_dispatch(ctx, "delegate_task", "{\"task\":\"ok\",\"role\":\"worker\",\"mode\":\"workspace-write\"}");
        csilk_json_t* oww = csilk_json_parse(rww);
        assert(oww && strcmp(csilk_json_get_string(oww, "mode"), "workspace-write") == 0);
        csilk_json_free(oww);
        free(rww);
        ctx->approval_policy = AI_APPROVAL_ON_REQUEST;
        printf("[PASS] 8. Tool filtering, model priority, cwd guard & write clamping\n");
    }

    /* 9. fork_context inherits parent user/assistant messages */
    {
        csilk_json_t* pm = csilk_json_array();
        csilk_json_t* u1 = csilk_json_object();
        csilk_json_add_string(u1, "role", "user");
        csilk_json_add_string(u1, "content", "Please remember FORK_MARKER_XYZ");
        csilk_json_array_append(pm, u1);
        csilk_json_t* a1 = csilk_json_object();
        csilk_json_add_string(a1, "role", "assistant");
        csilk_json_add_string(a1, "content", "Acknowledged.");
        csilk_json_array_append(pm, a1);
        ctx->parent_messages = pm;

        char* rf = ai_tool_dispatch(ctx, "delegate_task", "{\"task\":\"SCENARIO_FORK_CHECK\",\"fork_context\":true}");
        csilk_json_t* of = csilk_json_parse(rf);
        assert(of && csilk_json_as_bool(csilk_json_get(of, "ok"), false));
        assert(strstr(csilk_json_get_string(of, "summary"), "FORK_OK") != NULL);
        csilk_json_free(of);
        free(rf);
        ctx->parent_messages = NULL;
        csilk_json_free(pm);
        printf("[PASS] 9. fork_context inherits parent conversation\n");
    }

    /* 10. Layered [subagents] TOML config, features.subagents & event callback coverage */
    {
        write_file_text(ws_toml,
                        "[features]\n"
                        "subagents = false\n\n"
                        "[subagents]\n"
                        "max_concurrent = 3\n"
                        "max_depth = 2\n"
                        "default_max_turns = 14\n");
        pico_coding_config_t cfg;
        pico_coding_config_load(ws, NULL, &cfg);
        assert(cfg.has_subagents_enabled && cfg.subagents_enabled == false);
        assert(cfg.subagent_max_concurrent == 3);
        assert(cfg.subagent_max_depth == 2);
        assert(cfg.subagent_default_max_turns == 14);
        assert(pico_coding_config_apply_override(&cfg, "subagents.max_concurrent=5") == 0);
        assert(cfg.subagent_max_concurrent == 5);
        assert(pico_coding_config_apply_override(&cfg, "features.subagents=true") == 0);
        assert(cfg.subagents_enabled == true);

        pthread_mutex_lock(&g_ev.lock);
        assert(g_ev.saw_spawned);
        assert(g_ev.saw_started);
        assert(g_ev.saw_tool_call);
        assert(g_ev.saw_completed);
        assert(g_ev.saw_steered);
        assert(g_ev.saw_cancelled);
        assert(g_ev.saw_closed);
        pthread_mutex_unlock(&g_ev.lock);
        printf("[PASS] 10. Layered TOML/override config & event callback coverage\n");
    }

    /* 11. Shutdown leaves 0 active slots */
    {
        coding_subagent_shutdown_all();
        coding_subagent_info_t rem[CODING_SUBAGENT_MAX_SLOTS];
        assert(coding_subagent_list(rem, CODING_SUBAGENT_MAX_SLOTS) == 0);
        printf("[PASS] 11. coding_subagent_shutdown_all leaves 0 active slots\n");
    }

    /* 12. Frontmatter metadata: when_to_use, triggers (inline + YAML list), auto_invoke: false */
    {
        char billing_def[600], manual_def[600];
        snprintf(billing_def, sizeof(billing_def), "%s/billing_bot.md", ws_agents);
        snprintf(manual_def, sizeof(manual_def), "%s/manual_only.md", ws_agents);
        write_file_text(billing_def,
                        "---\n"
                        "name: billing_bot\n"
                        "description: Billing specialist\n"
                        "when_to_use: Questions about billing, invoices, or payments\n"
                        "triggers:\n"
                        "  - billing\n"
                        "  - invoice\n"
                        "  - Bill\n"
                        "mode: read-only\n"
                        "auto_invoke: true\n"
                        "---\n"
                        "BILLING_BOT_PROMPT\n");
        write_file_text(manual_def,
                        "---\n"
                        "name: manual_only\n"
                        "description: Manual specialist\n"
                        "triggers: secret_manual_kw\n"
                        "auto_invoke: false\n"
                        "---\n"
                        "MANUAL_PROMPT\n");
        coding_subagent_def_t def;
        assert(coding_subagent_find_def(ws, "billing_bot", &def));
        assert(def.auto_invoke == true);
        assert(strstr(def.when_to_use, "invoices") != NULL);
        assert(strstr(def.triggers, "billing") != NULL);
        assert(strstr(def.triggers, "invoice") != NULL);
        assert(strstr(def.triggers, "Bill") != NULL);

        assert(coding_subagent_find_def(ws, "manual_only", &def));
        assert(def.auto_invoke == false);
        assert(strstr(def.triggers, "secret_manual_kw") != NULL);

        char ex_path[PATH_MAX] = {0};
        char ex_err[256] = {0};
        assert(coding_subagent_create_def_file_ex(ws,
                                                  true,
                                                  "perf_bot",
                                                  "Perf specialist",
                                                  "Latency profiling and flamegraphs",
                                                  "latency,profiler,performance optimization",
                                                  AI_SANDBOX_READ_ONLY,
                                                  ex_path,
                                                  sizeof(ex_path),
                                                  ex_err,
                                                  sizeof(ex_err)) == 0);
        assert(coding_subagent_find_def(ws, "perf_bot", &def));
        assert(strstr(def.when_to_use, "flamegraphs") != NULL);
        assert(strstr(def.triggers, "performance optimization") != NULL);
        printf("[PASS] 12. Frontmatter when_to_use, triggers & auto_invoke parsing + create_ex\n");
    }

    /* 13. Task routing engine (auto_mode, opt-out, EN/ZH, parallel, custom triggers, write gating, ctx pressure) */
    {
        coding_subagent_route_t r;
        coding_subagent_route_input_t in;

        /* auto_mode = off -> direct */
        memset(&in, 0, sizeof(in));
        in.workspace_root = ws;
        in.user_prompt = "Please map out the architecture and call chain of the entire project";
        in.parent_sandbox = AI_SANDBOX_WORKSPACE_WRITE;
        in.parent_approval = AI_APPROVAL_ON_REQUEST;
        in.auto_mode = CODING_SUBAGENT_AUTO_OFF;
        coding_subagent_route_task(&in, &r);
        assert(!r.should_delegate);
        assert(r.strategy == CODING_SUBAGENT_STRATEGY_DIRECT);

        /* Trivial greeting & opt-out -> direct */
        in.auto_mode = CODING_SUBAGENT_AUTO_BALANCED;
        in.user_prompt = "hello";
        coding_subagent_route_task(&in, &r);
        assert(!r.should_delegate);

        in.user_prompt = "Please map out the entire project architecture without using a subagent";
        coding_subagent_route_task(&in, &r);
        assert(!r.should_delegate);

        /* Broad exploration EN & ZH -> explorer */
        in.user_prompt = "Please trace the call chain across the codebase architecture";
        coding_subagent_route_task(&in, &r);
        assert(r.should_delegate);
        assert(r.strategy == CODING_SUBAGENT_STRATEGY_DELEGATE_SYNC);
        assert(strcmp(r.recommended_role, "explorer") == 0);
        assert(r.recommended_mode == AI_SANDBOX_READ_ONLY);

        in.user_prompt = "Please investigate and map out the source call chain and module architecture of the entire project";
        coding_subagent_route_task(&in, &r);
        assert(r.should_delegate);
        assert(strcmp(r.recommended_role, "explorer") == 0);

        /* Security / diff review -> reviewer */
        in.user_prompt = "Please do a security code review on git diff for memory leak bugs";
        coding_subagent_route_task(&in, &r);
        assert(r.should_delegate);
        assert(strcmp(r.recommended_role, "reviewer") == 0);

        /* Multi-part parallel prompt -> spawn_parallel with explorer + reviewer */
        in.user_prompt = "1. Map out the entire project architecture and call chain 2. Audit security vulnerabilities and deadlock risks; analyze in parallel";
        coding_subagent_route_task(&in, &r);
        assert(r.should_delegate);
        assert(r.strategy == CODING_SUBAGENT_STRATEGY_SPAWN_PARALLEL);
        assert(r.secondary_role[0] != '\0');

        /* Custom trigger routes to billing_bot; manual_only is skipped */
        in.user_prompt = "Help me check the recent bill invoice calculation logic";
        coding_subagent_route_task(&in, &r);
        assert(r.should_delegate);
        assert(strcmp(r.recommended_role, "billing_bot") == 0);

        in.user_prompt = "Please check secret_manual_kw in this repo";
        coding_subagent_route_task(&in, &r);
        assert(strcmp(r.recommended_role, "manual_only") != 0);

        /* Write-capability gating for worker */
        in.user_prompt = "Please refactor multiple files across the module to clean up handlers";
        in.parent_approval = AI_APPROVAL_ON_REQUEST;
        coding_subagent_route_task(&in, &r);
        assert(!r.write_capable);
        assert(strcmp(r.recommended_role, "worker") != 0);

        in.parent_approval = AI_APPROVAL_NEVER;
        in.parent_sandbox = AI_SANDBOX_WORKSPACE_WRITE;
        coding_subagent_route_task(&in, &r);
        assert(r.write_capable);
        assert(r.should_delegate);
        assert(strcmp(r.recommended_role, "worker") == 0);
        assert(r.recommended_mode == AI_SANDBOX_WORKSPACE_WRITE);

        /* Aggressive vs balanced threshold */
        in.parent_approval = AI_APPROVAL_ON_REQUEST;
        in.user_prompt = "where is the main loop function defined";
        in.auto_mode = CODING_SUBAGENT_AUTO_BALANCED;
        coding_subagent_route_task(&in, &r);
        assert(!r.should_delegate);
        in.auto_mode = CODING_SUBAGENT_AUTO_AGGRESSIVE;
        coding_subagent_route_task(&in, &r);
        assert(r.should_delegate);
        assert(strcmp(r.recommended_role, "explorer") == 0);

        /* Context pressure boost & fork_context detection */
        in.auto_mode = CODING_SUBAGENT_AUTO_BALANCED;
        in.user_prompt = "Based on that earlier discussion, trace the call chain here";
        in.history_msg_count = 16;
        in.estimated_context_tokens = 80000;
        in.context_window = 128000;
        coding_subagent_route_task(&in, &r);
        assert(r.should_delegate);
        assert(r.fork_context == true);
        assert(strstr(r.matched_signals, "context_pressure") != NULL);
        printf("[PASS] 13. Task routing engine (EN/ZH, parallel, triggers, write gating, ctx pressure)\n");
    }

    /* 14. Automatic role inference through delegate_task */
    {
        coding_subagent_set_auto_mode(CODING_SUBAGENT_AUTO_BALANCED);
        char* r_omit = ai_tool_dispatch(
            ctx,
            "delegate_task",
            "{\"task\":\"Please review git diff for security vulnerabilities and memory leak\"}");
        csilk_json_t* o1 = csilk_json_parse(r_omit);
        assert(o1 && csilk_json_as_bool(csilk_json_get(o1, "ok"), false));
        assert(strcmp(csilk_json_get_string(o1, "role"), "reviewer") == 0);
        assert(csilk_json_as_bool(csilk_json_get(o1, "auto_routed_role"), false) == true);
        csilk_json_free(o1);
        free(r_omit);

        char* r_auto = ai_tool_dispatch(
            ctx,
            "delegate_task",
            "{\"task\":\"Check invoice billing calculation\",\"role\":\"auto\"}");
        csilk_json_t* o2 = csilk_json_parse(r_auto);
        assert(o2 && csilk_json_as_bool(csilk_json_get(o2, "ok"), false));
        assert(strcmp(csilk_json_get_string(o2, "role"), "billing_bot") == 0);
        assert(csilk_json_as_bool(csilk_json_get(o2, "auto_routed_role"), false) == true);
        csilk_json_free(o2);
        free(r_auto);

        char* r_exp = ai_tool_dispatch(
            ctx,
            "delegate_task",
            "{\"task\":\"Inspect hello.txt\",\"role\":\"explorer\"}");
        csilk_json_t* o3 = csilk_json_parse(r_exp);
        assert(o3 && csilk_json_as_bool(csilk_json_get(o3, "ok"), false));
        assert(strcmp(csilk_json_get_string(o3, "role"), "explorer") == 0);
        assert(csilk_json_as_bool(csilk_json_get(o3, "auto_routed_role"), false) == false);
        csilk_json_free(o3);
        free(r_exp);
        coding_subagent_shutdown_all();
        printf("[PASS] 14. Automatic role inference via delegate_task & auto_routed_role flag\n");
    }

    /* 15. Runtime loop_env.c prompt injection E2E */
    {
        ai_runtime_context_t rctx;
        ai_runtime_result_t  rres;

        /* Case A: complex prompt + auto_mode=auto -> roles + policy + routing hint */
        ai_runtime_context_init(&rctx);
        rctx.user_id = 1;
        rctx.enable_coding_tools = true;
        rctx.disable_stream = true;
        rctx.sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;
        rctx.approval_policy = AI_APPROVAL_ON_REQUEST;
        rctx.limits.max_iterations = 2;
        snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", ws);
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "mock");
        snprintf(rctx.model_name, sizeof(rctx.model_name), "parent-model");
        snprintf(rctx.subagent_auto_mode, sizeof(rctx.subagent_auto_mode), "auto");
        csilk_json_t* u1 = csilk_json_object();
        csilk_json_add_string(u1, "role", "user");
        csilk_json_add_string(u1, "content", "Please map out the entire project architecture and audit security vulnerabilities in parallel");
        csilk_json_array_append(rctx.messages, u1);
        rres = ai_runtime_execute_with_callbacks(NULL, &rctx, NULL, NULL, NULL);
        free(rres.final_content);
        ai_runtime_context_free(&rctx);
        pthread_mutex_lock(&g_mock.lock);
        assert(strstr(g_mock.last_system_prompt, "[AVAILABLE SUBAGENT ROLES]") != NULL);
        assert(strstr(g_mock.last_system_prompt, "[AUTONOMOUS DELEGATION POLICY]") != NULL);
        assert(strstr(g_mock.last_system_prompt, "[SUBAGENT AUTO-ROUTING HINT]") == NULL);
        assert(strstr(g_mock.last_messages_dump, "[SUBAGENT AUTO-ROUTING HINT]") != NULL);
        assert(strstr(g_mock.last_messages_dump, "spawn_parallel") != NULL);
        pthread_mutex_unlock(&g_mock.lock);

        /* Case B: trivial prompt -> roles + policy, NO routing hint */
        ai_runtime_context_init(&rctx);
        rctx.user_id = 1;
        rctx.enable_coding_tools = true;
        rctx.disable_stream = true;
        rctx.limits.max_iterations = 2;
        snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", ws);
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "mock");
        snprintf(rctx.model_name, sizeof(rctx.model_name), "parent-model");
        snprintf(rctx.subagent_auto_mode, sizeof(rctx.subagent_auto_mode), "auto");
        csilk_json_t* u2 = csilk_json_object();
        csilk_json_add_string(u2, "role", "user");
        csilk_json_add_string(u2, "content", "hello");
        csilk_json_array_append(rctx.messages, u2);
        rres = ai_runtime_execute_with_callbacks(NULL, &rctx, NULL, NULL, NULL);
        free(rres.final_content);
        ai_runtime_context_free(&rctx);
        pthread_mutex_lock(&g_mock.lock);
        assert(strstr(g_mock.last_system_prompt, "[AVAILABLE SUBAGENT ROLES]") != NULL);
        assert(strstr(g_mock.last_system_prompt, "[SUBAGENT AUTO-ROUTING HINT]") == NULL);
        pthread_mutex_unlock(&g_mock.lock);

        /* Case C: auto_mode=off -> NO routing hint & disabled message */
        ai_runtime_context_init(&rctx);
        rctx.user_id = 1;
        rctx.enable_coding_tools = true;
        rctx.disable_stream = true;
        rctx.limits.max_iterations = 2;
        snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", ws);
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "mock");
        snprintf(rctx.model_name, sizeof(rctx.model_name), "parent-model");
        snprintf(rctx.subagent_auto_mode, sizeof(rctx.subagent_auto_mode), "off");
        csilk_json_t* u3 = csilk_json_object();
        csilk_json_add_string(u3, "role", "user");
        csilk_json_add_string(u3, "content", "Please map out the entire project architecture and audit security vulnerabilities in parallel");
        csilk_json_array_append(rctx.messages, u3);
        rres = ai_runtime_execute_with_callbacks(NULL, &rctx, NULL, NULL, NULL);
        free(rres.final_content);
        ai_runtime_context_free(&rctx);
        pthread_mutex_lock(&g_mock.lock);
        assert(strstr(g_mock.last_system_prompt, "Automatic delegation is disabled") != NULL);
        assert(strstr(g_mock.last_system_prompt, "[SUBAGENT AUTO-ROUTING HINT]") == NULL);
        pthread_mutex_unlock(&g_mock.lock);

        /* Case D: subagent tools disabled -> NEITHER roles NOR hint */
        ai_runtime_context_init(&rctx);
        rctx.user_id = 1;
        rctx.enable_coding_tools = true;
        rctx.disable_stream = true;
        rctx.limits.max_iterations = 2;
        snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", ws);
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "mock");
        snprintf(rctx.model_name, sizeof(rctx.model_name), "parent-model");
        snprintf(rctx.subagent_auto_mode, sizeof(rctx.subagent_auto_mode), "auto");
        snprintf(rctx.disallowed_tools,
                 sizeof(rctx.disallowed_tools),
                 "delegate_task,spawn_agent,send_to_agent,wait_agent,list_agents,close_agent");
        csilk_json_t* u4 = csilk_json_object();
        csilk_json_add_string(u4, "role", "user");
        csilk_json_add_string(u4, "content", "Please map out the entire project architecture and audit security vulnerabilities in parallel");
        csilk_json_array_append(rctx.messages, u4);
        rres = ai_runtime_execute_with_callbacks(NULL, &rctx, NULL, NULL, NULL);
        free(rres.final_content);
        ai_runtime_context_free(&rctx);
        pthread_mutex_lock(&g_mock.lock);
        assert(strstr(g_mock.last_system_prompt, "[AVAILABLE SUBAGENT ROLES]") == NULL);
        assert(strstr(g_mock.last_system_prompt, "[SUBAGENT AUTO-ROUTING HINT]") == NULL);
        pthread_mutex_unlock(&g_mock.lock);
        printf("[PASS] 15. Runtime loop_env.c prompt & routing hint injection E2E\n");
    }

    /* 16. Layered config, override & persistence for subagents.auto_mode */
    {
        write_file_text(ws_toml,
                        "[subagents]\n"
                        "max_concurrent = 3\n"
                        "max_depth = 2\n"
                        "default_max_turns = 14\n"
                        "auto_mode = \"aggressive\"\n");
        pico_coding_config_t cfg;
        pico_coding_config_load(ws, NULL, &cfg);
        assert(cfg.has_subagent_auto_mode);
        assert(strcmp(cfg.subagent_auto_mode, "aggressive") == 0);
        assert(pico_coding_config_apply_override(&cfg, "subagents.auto_mode=off") == 0);
        assert(strcmp(cfg.subagent_auto_mode, "off") == 0);
        assert(pico_coding_config_apply_override(&cfg, "subagents.auto_mode=bogus") == -1);

        char aerr[256] = {0};
        assert(pico_coding_config_set_subagent_auto_mode("aggressive", true, ws, aerr, sizeof(aerr)) == 0);
        unlink(ws_toml);
        pico_coding_config_load(ws, NULL, &cfg);
        assert(cfg.has_subagent_auto_mode);
        assert(strcmp(cfg.subagent_auto_mode, "aggressive") == 0);

        /* Ensure sibling keys inside subagents are preserved */
        assert(pico_coding_config_set_subagent_auto_mode("off", true, ws, aerr, sizeof(aerr)) == 0);
        pico_coding_config_load(ws, NULL, &cfg);
        assert(strcmp(cfg.subagent_auto_mode, "off") == 0);
        coding_subagent_set_auto_mode(CODING_SUBAGENT_AUTO_BALANCED);
        printf("[PASS] 16. Layered config, override & persistence for subagents.auto_mode\n");
    }

    /* 17. Budget wrap-up convergence: notice + no tools + thinking-only fallback */
    {
        /* Case A: max_iterations=2 exhausted by tool calls -> wrap-up summary succeeds */
        pthread_mutex_lock(&g_mock.lock);
        g_mock.saw_wrap_notice = false;
        g_mock.saw_wrap_without_tools = false;
        pthread_mutex_unlock(&g_mock.lock);

        ai_runtime_context_t rctx;
        ai_runtime_context_init(&rctx);
        rctx.user_id = 1;
        rctx.enable_coding_tools = true;
        rctx.disable_stream = true;
        rctx.limits.max_iterations = 2;
        snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", ws);
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "mock");
        snprintf(rctx.model_name, sizeof(rctx.model_name), "parent-model");
        csilk_json_t* u = csilk_json_object();
        csilk_json_add_string(u, "role", "user");
        csilk_json_add_string(u, "content", "BUDGET_WRAP_TEST");
        csilk_json_array_append(rctx.messages, u);

        ai_runtime_result_t rres = ai_runtime_execute_with_callbacks(NULL, &rctx, NULL, NULL, NULL);
        assert(rres.status.code == AI_RUNTIME_ERR_OK);
        assert(strcmp(rres.stats.finish_reason, "budget") == 0);
        assert(rres.final_content != NULL && strstr(rres.final_content, "BUDGET_WRAP_SUMMARY_OK") != NULL);
        pthread_mutex_lock(&g_mock.lock);
        assert(g_mock.saw_wrap_notice == true);
        assert(g_mock.saw_wrap_without_tools == true);
        pthread_mutex_unlock(&g_mock.lock);
        free(rres.final_content);
        ai_runtime_context_free(&rctx);

        /* Case B: first wrap-up returns reasoning_content only -> retries once with enable_thinking=false */
        pthread_mutex_lock(&g_mock.lock);
        g_mock.saw_wrap_notice = false;
        g_mock.saw_wrap_without_tools = false;
        g_mock.saw_wrap_think_disabled = false;
        g_mock.wrap_think_only_attempts = 0;
        pthread_mutex_unlock(&g_mock.lock);

        ai_runtime_context_init(&rctx);
        rctx.user_id = 1;
        rctx.enable_coding_tools = true;
        rctx.disable_stream = true;
        rctx.limits.max_iterations = 2;
        snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", ws);
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "mock");
        snprintf(rctx.model_name, sizeof(rctx.model_name), "parent-model");
        u = csilk_json_object();
        csilk_json_add_string(u, "role", "user");
        csilk_json_add_string(u, "content", "BUDGET_WRAP_THINK_ONLY_TEST");
        csilk_json_array_append(rctx.messages, u);

        rres = ai_runtime_execute_with_callbacks(NULL, &rctx, NULL, NULL, NULL);
        assert(rres.status.code == AI_RUNTIME_ERR_OK);
        assert(strcmp(rres.stats.finish_reason, "budget") == 0);
        assert(rres.final_content != NULL && strstr(rres.final_content, "BUDGET_WRAP_THINK_RECOVERED") != NULL);
        pthread_mutex_lock(&g_mock.lock);
        assert(g_mock.saw_wrap_notice == true);
        assert(g_mock.saw_wrap_without_tools == true);
        assert(g_mock.saw_wrap_think_disabled == true);
        assert(g_mock.wrap_think_only_attempts == 2);
        pthread_mutex_unlock(&g_mock.lock);
        free(rres.final_content);
        ai_runtime_context_free(&rctx);
        printf("[PASS] 17. Budget wrap-up convergence & thinking-only fallback E2E\n");
    }

    /* 18. Immediate cancellation propagation for sync delegate_task & wait_agent */
    {
        /* 18a: sync delegate_task propagates sync_cancel_token immediately */
        volatile bool        sync_cancel = false;
        sa_cancel_trigger_t  trig_s = {.flag = &sync_cancel, .delay_ms = 120};
        pthread_t            thr_s;
        assert(pthread_create(&thr_s, NULL, sa_cancel_trigger_thread, &trig_s) == 0);

        coding_subagent_spawn_opts_t sopts = {
            .user_id = 1,
            .task = "STALL_CANCEL_TEST",
            .role = "explorer",
            .workspace_root = ws,
            .parent_sandbox = AI_SANDBOX_READ_ONLY,
            .parent_approval = AI_APPROVAL_NEVER,
            .provider_id = "mock",
            .model_name = "parent-model",
            .background = false,
            .sync_cancel_token = &sync_cancel,
        };
        coding_subagent_info_t sinfo;
        char*                  ssum = NULL;
        char                   serr[256] = {0};
        int64_t                t0 = sa_test_mono_ms();
        assert(coding_subagent_spawn(&sopts, &sinfo, &ssum, serr, sizeof(serr)) == 0);
        int64_t dt_sync = sa_test_mono_ms() - t0;
        pthread_join(thr_s, NULL);
        free(ssum);
        assert(sinfo.status == CODING_SUBAGENT_CANCELLED);
        assert(dt_sync < 1000);

        /* 18b: wait_cancel aborts promptly and signals background subagent */
        coding_subagent_spawn_opts_t bopts = sopts;
        bopts.background = true;
        bopts.sync_cancel_token = NULL;
        coding_subagent_info_t binfo;
        char                   berr[256] = {0};
        assert(coding_subagent_spawn(&bopts, &binfo, NULL, berr, sizeof(berr)) == 0);

        volatile bool       wait_cancel = false;
        sa_cancel_trigger_t trig_w = {.flag = &wait_cancel, .delay_ms = 120};
        pthread_t           thr_w;
        assert(pthread_create(&thr_w, NULL, sa_cancel_trigger_thread, &trig_w) == 0);
        const char*            ids[1] = {binfo.agent_id};
        coding_subagent_info_t winfos[1];
        size_t                 wcnt = 0;
        bool                   wtmo = false;
        char                   werr[256] = {0};
        int64_t                wt0 = sa_test_mono_ms();
        int wrc = coding_subagent_wait_cancel(
            ids, 1, true, 10000, winfos, NULL, 1, &wcnt, &wtmo, &wait_cancel, werr, sizeof(werr));
        int64_t dt_wait = sa_test_mono_ms() - wt0;
        pthread_join(thr_w, NULL);
        assert(wrc != 0 && strstr(werr, "cancel") != NULL);
        assert(dt_wait < 1000);
        (void)coding_subagent_close("all", NULL, 0);
        printf("[PASS] 18. Immediate cancellation propagation (sync delegate %lldms, wait %lldms)\n",
               (long long)dt_sync,
               (long long)dt_wait);
    }

    ai_tool_context_free(ctx);
    coding_subagent_set_event_callback(NULL, NULL);
    pthread_mutex_destroy(&g_ev.lock);
    pico_local_runtime_shutdown();
    mock_stop();

    char rm_cmd[600];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", root);
    (void)system(rm_cmd);

    printf("ALL test_subagent assertions PASSED.\n");
    return 0;
}
