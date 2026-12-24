#include "cli/runner/runner_client.h"

#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/policy/permission.h"
#include "services/ai/tools/registry.h"
#include "services/ai/ai_tools.h"

#include <curl/curl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_runner_stop = 0;

static void
runner_sig_handler(int sig)
{
    (void)sig;
    g_runner_stop = 1;
}

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} http_buf_t;

static size_t
http_write_cb(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    size_t      bytes = size * nmemb;
    http_buf_t* b = (http_buf_t*)userdata;
    if (b->len + bytes + 1 > b->cap) {
        size_t ncap = b->cap == 0 ? (bytes + 1024) : (b->cap * 2 + bytes);
        char*  nb = (char*)realloc(b->data, ncap);
        if (!nb) {
            return 0;
        }
        b->data = nb;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, ptr, bytes);
    b->len += bytes;
    b->data[b->len] = '\0';
    return bytes;
}

static long
http_json_request(const char* method,
                  const char* url,
                  const char* bearer_token,
                  const char* body_json,
                  int         timeout_sec,
                  char**      out_body)
{
    if (out_body) {
        *out_body = NULL;
    }
    CURL* curl = curl_easy_init();
    if (!curl) {
        return -1;
    }
    http_buf_t         resp = {0};
    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    if (bearer_token && bearer_token[0]) {
        char auth_hdr[1024];
        snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s", bearer_token);
        headers = curl_slist_append(headers, auth_hdr);
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    if (body_json) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_json);
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)(timeout_sec > 0 ? timeout_sec : 30));
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode res = curl_easy_perform(curl);
    long     code = 0;
    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    } else {
        code = -1;
    }
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (out_body) {
        *out_body = resp.data ? resp.data : strdup("");
    } else {
        free(resp.data);
    }
    return code;
}

typedef struct {
    char*  output;
    size_t out_len;
    size_t out_cap;
    char   diff_path[PATH_MAX];
    char*  diff_text;
} runner_capture_t;

static void
capture_chunk_cb(const char* call_id, const char* stream, const char* chunk, void* udata)
{
    (void)call_id;
    (void)stream;
    runner_capture_t* cap = (runner_capture_t*)udata;
    if (!cap || !chunk || !chunk[0] || cap->out_len >= 16384) {
        return;
    }
    size_t clen = strlen(chunk);
    if (cap->out_len + clen + 1 > cap->out_cap) {
        size_t ncap = cap->out_cap == 0 ? (clen + 1024) : (cap->out_cap * 2 + clen);
        if (ncap > 17000) {
            ncap = 17000;
        }
        char* nb = (char*)realloc(cap->output, ncap);
        if (!nb) {
            return;
        }
        cap->output = nb;
        cap->out_cap = ncap;
    }
    size_t copy = clen;
    if (cap->out_len + copy >= cap->out_cap) {
        copy = cap->out_cap - cap->out_len - 1;
    }
    memcpy(cap->output + cap->out_len, chunk, copy);
    cap->out_len += copy;
    cap->output[cap->out_len] = '\0';
}

static void
capture_diff_cb(const char* call_id, const char* path, const char* diff_text, void* udata)
{
    (void)call_id;
    runner_capture_t* cap = (runner_capture_t*)udata;
    if (!cap || !diff_text || !diff_text[0]) {
        return;
    }
    snprintf(cap->diff_path, sizeof(cap->diff_path), "%s", path ? path : "");
    free(cap->diff_text);
    cap->diff_text = strdup(diff_text);
}

static bool
prompt_local_approval(const char* tool_name, const char* args_json, const char* reason)
{
    FILE* tty_in = fopen("/dev/tty", "r");
    FILE* tty_out = fopen("/dev/tty", "w");
    if (!tty_in || !tty_out) {
        if (tty_in) {
            fclose(tty_in);
        }
        if (tty_out) {
            fclose(tty_out);
        }
        return false;
    }
    fprintf(tty_out, "\n[RUNNER LOCAL APPROVAL] %s (%s)\n  args: %s\nAllow? [y/N]: ",
            tool_name, reason ? reason : "", args_json ? args_json : "{}");
    fflush(tty_out);
    char line[64] = {0};
    bool ok = (fgets(line, sizeof(line), tty_in) != NULL && (line[0] == 'y' || line[0] == 'Y'));
    fclose(tty_in);
    fclose(tty_out);
    return ok;
}

static void
trim_trailing_slash(char* url)
{
    size_t len = strlen(url);
    while (len > 0 && url[len - 1] == '/') {
        url[--len] = '\0';
    }
}

static char*
login_for_token(const char* server_url, const char* username, const char* password)
{
    char url[1024];
    snprintf(url, sizeof(url), "%s/api/auth/login", server_url);
    csilk_json_t* req = csilk_json_object();
    csilk_json_add_string(req, "username", username);
    csilk_json_add_string(req, "password", password);
    size_t len = 0;
    char*  body = csilk_json_serialize(req, &len);
    csilk_json_free(req);

    char* resp_str = NULL;
    long  code = http_json_request("POST", url, NULL, body, 15, &resp_str);
    free(body);
    if (code != 200 || !resp_str) {
        free(resp_str);
        return NULL;
    }
    csilk_json_t* parsed = csilk_json_parse(resp_str);
    free(resp_str);
    if (!parsed) {
        return NULL;
    }
    csilk_json_t* data = csilk_json_get(parsed, "data");
    const char*   tok = data ? csilk_json_get_string(data, "token") : NULL;
    char*         out = (tok && tok[0]) ? strdup(tok) : NULL;
    csilk_json_free(parsed);
    return out;
}

static char*
register_runner(const char*          server_url,
                const char*          token,
                const char*          name,
                const char*          ws_real,
                ai_sandbox_mode_t    sandbox,
                ai_approval_policy_t approval,
                ai_sandbox_mode_t*   out_effective_sandbox)
{
    if (out_effective_sandbox) {
        *out_effective_sandbox = sandbox;
    }
    char url[1024];
    snprintf(url, sizeof(url), "%s/api/runners/register", server_url);

    char hostname[128] = "localhost";
    gethostname(hostname, sizeof(hostname) - 1);
    struct utsname uts;
    char           os_str[160] = "linux";
    if (uname(&uts) == 0) {
        snprintf(os_str, sizeof(os_str), "%.64s %.64s", uts.sysname, uts.machine);
    }

    char* ws_ctx = coding_build_workspace_prompt(ws_real, sandbox, approval);

    csilk_json_t* req = csilk_json_object();
    csilk_json_add_string(req, "name", (name && name[0]) ? name : hostname);
    csilk_json_add_string(req, "hostname", hostname);
    csilk_json_add_string(req, "os", os_str);
    csilk_json_add_string(req, "workspace_root", ws_real);
    if (ws_ctx) {
        csilk_json_add_string(req, "workspace_context", ws_ctx);
        free(ws_ctx);
    }
    csilk_json_add_string(req, "sandbox_mode", ai_sandbox_mode_to_string(sandbox));
    csilk_json_add_string(req, "approval_policy", ai_approval_policy_to_string(approval));

    size_t len = 0;
    char*  body = csilk_json_serialize(req, &len);
    csilk_json_free(req);

    char* resp_str = NULL;
    long  code = http_json_request("POST", url, token, body, 15, &resp_str);
    free(body);
    if (code != 200 || !resp_str) {
        free(resp_str);
        return NULL;
    }
    csilk_json_t* parsed = csilk_json_parse(resp_str);
    free(resp_str);
    if (!parsed) {
        return NULL;
    }
    csilk_json_t* data = csilk_json_get(parsed, "data");
    const char*   rid = data ? csilk_json_get_string(data, "runner_id") : NULL;
    const char*   eff_sb_s = data ? csilk_json_get_string(data, "sandbox_mode") : NULL;
    if (out_effective_sandbox && eff_sb_s && eff_sb_s[0]) {
        ai_sandbox_mode_t srv_sb = ai_sandbox_mode_from_string(eff_sb_s);
        if (srv_sb < sandbox) {
            *out_effective_sandbox = srv_sb;
        }
    }
    char*         out = (rid && rid[0]) ? strdup(rid) : NULL;
    csilk_json_free(parsed);
    return out;
}

static void
print_runner_usage(void)
{
    printf("Usage: pico-agent runner --server <url> [options]\n"
           "Options:\n"
           "  --server <url>           Cloud pico-agent server URL (required)\n"
           "  --token <jwt>            Bearer JWT (or env PICO_AGENT_TOKEN)\n"
           "  --username <u>           Username for auto-login\n"
           "  --password <p>           Password for auto-login\n"
           "  --cwd <dir>              Local workspace directory (default: .)\n"
           "  --name <label>           Display name for this runner (default: hostname)\n"
           "  --sandbox <mode>         read-only | workspace-write | danger-full-access\n"
           "  --approval <policy>      untrusted | on-request | on-failure | never\n"
           "  --approval-mode <mode>   remote (default; cloud UI approval, no local TTY prompt) | local (prompt on /dev/tty)\n"
           "  --poll-ms <ms>           Long-poll wait interval in ms (default: 5000)\n"
           "  --help                   Show this help message\n");
}

int
pico_runner_run(int argc, char** argv)
{
    const char*          server_raw = NULL;
    const char*          token_arg = getenv("PICO_AGENT_TOKEN");
    const char*          username = NULL;
    const char*          password = NULL;
    const char*          cwd = ".";
    const char*          name = NULL;
    ai_sandbox_mode_t    sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    ai_approval_policy_t approval = AI_APPROVAL_ON_REQUEST;
    bool                 local_approval = false;
    int                  poll_ms = 5000;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_runner_usage();
            return 0;
        } else if (strcmp(argv[i], "--server") == 0 && i + 1 < argc) {
            server_raw = argv[++i];
        } else if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            token_arg = argv[++i];
        } else if (strcmp(argv[i], "--username") == 0 && i + 1 < argc) {
            username = argv[++i];
        } else if (strcmp(argv[i], "--password") == 0 && i + 1 < argc) {
            password = argv[++i];
        } else if (strcmp(argv[i], "--cwd") == 0 && i + 1 < argc) {
            cwd = argv[++i];
        } else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            name = argv[++i];
        } else if (strcmp(argv[i], "--sandbox") == 0 && i + 1 < argc) {
            sandbox = ai_sandbox_mode_from_string(argv[++i]);
        } else if (strcmp(argv[i], "--approval") == 0 && i + 1 < argc) {
            approval = ai_approval_policy_from_string(argv[++i]);
        } else if (strcmp(argv[i], "--approval-mode") == 0 && i + 1 < argc) {
            local_approval = (strcmp(argv[++i], "local") == 0);
        } else if (strcmp(argv[i], "--poll-ms") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= 200 && v <= 20000) {
                poll_ms = v;
            }
        }
    }

    if (!server_raw || !server_raw[0]) {
        fprintf(stderr, "Error: --server <url> is required\n");
        print_runner_usage();
        return 1;
    }
    char server_url[512];
    snprintf(server_url, sizeof(server_url), "%s", server_raw);
    trim_trailing_slash(server_url);

    char ws_real[PATH_MAX];
    if (!realpath(cwd, ws_real)) {
        fprintf(stderr, "Error: workspace directory does not exist: %s\n", cwd);
        return 1;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);
    ai_tool_registry_init();
    ai_permission_set_user_role(1, AI_USER_ROLE_ADMIN);

    char* owned_token = NULL;
    if (token_arg && token_arg[0]) {
        owned_token = strdup(token_arg);
    } else if (username && password) {
        owned_token = login_for_token(server_url, username, password);
    }
    if (!owned_token || !owned_token[0]) {
        fprintf(stderr, "Error: provide --token <jwt> (or PICO_AGENT_TOKEN) or --username/--password\n");
        free(owned_token);
        curl_global_cleanup();
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = runner_sig_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    g_runner_stop = 0;
    ai_sandbox_mode_t eff_sb = sandbox;
    char* runner_id = register_runner(server_url, owned_token, name, ws_real, sandbox, approval, &eff_sb);
    if (!runner_id) {
        fprintf(stderr, "Error: failed to register runner with %s\n", server_url);
        free(owned_token);
        curl_global_cleanup();
        return 1;
    }
    if (eff_sb < sandbox) {
        fprintf(stderr,
                "runner: server clamped sandbox_mode from %s to %s\n",
                ai_sandbox_mode_to_string(sandbox),
                ai_sandbox_mode_to_string(eff_sb));
        sandbox = eff_sb;
    }
    fprintf(stderr,
            "pico-agent runner registered: id=%s workspace=%s sandbox=%s approval=%s\n",
            runner_id,
            ws_real,
            ai_sandbox_mode_to_string(sandbox),
            ai_approval_policy_to_string(approval));
    fflush(stderr);

    int backoff_sec = 1;
    while (!g_runner_stop) {
        char poll_url[1024];
        char poll_body[64];
        snprintf(poll_url, sizeof(poll_url), "%s/api/runners/%s/poll", server_url, runner_id);
        snprintf(poll_body, sizeof(poll_body), "{\"wait_ms\":%d}", poll_ms);

        char* resp_str = NULL;
        long  code = http_json_request(
            "POST", poll_url, owned_token, poll_body, (poll_ms / 1000) + 15, &resp_str);
        if (g_runner_stop) {
            free(resp_str);
            break;
        }
        if (code == 404) {
            fprintf(stderr, "runner: server returned 404, re-registering...\n");
            free(resp_str);
            free(runner_id);
            ai_sandbox_mode_t re_eff_sb = sandbox;
            runner_id = register_runner(server_url, owned_token, name, ws_real, sandbox, approval, &re_eff_sb);
            if (runner_id && re_eff_sb < sandbox) {
                fprintf(stderr,
                        "runner: server clamped sandbox_mode from %s to %s\n",
                        ai_sandbox_mode_to_string(sandbox),
                        ai_sandbox_mode_to_string(re_eff_sb));
                sandbox = re_eff_sb;
            }
            if (!runner_id) {
                sleep(backoff_sec);
                if (backoff_sec < 5) {
                    backoff_sec++;
                }
            }
            continue;
        }
        if (code != 200 || !resp_str) {
            free(resp_str);
            sleep(backoff_sec);
            if (backoff_sec < 5) {
                backoff_sec++;
            }
            continue;
        }
        backoff_sec = 1;

        csilk_json_t* parsed = csilk_json_parse(resp_str);
        free(resp_str);
        if (!parsed) {
            continue;
        }
        csilk_json_t* data = csilk_json_get(parsed, "data");
        csilk_json_t* job = data ? csilk_json_get(data, "job") : NULL;
        if (!job || !csilk_json_is_object(job)) {
            csilk_json_free(parsed);
            continue;
        }

        const char* job_id = csilk_json_get_string(job, "job_id");
        const char* call_id = csilk_json_get_string(job, "call_id");
        const char* tool_name = csilk_json_get_string(job, "tool_name");
        const char* args_str = csilk_json_get_string(job, "arguments");

        runner_capture_t cap = {0};
        char*            result_json = NULL;

        if (!tool_name || !ai_tool_coding_is_coding_tool(tool_name)) {
            result_json = strdup("{\"error\":\"runner_rejected_non_coding_tool\"}");
        } else {
            csilk_json_t* args = csilk_json_parse(args_str ? args_str : "{}");
            if (!args || !csilk_json_is_object(args)) {
                csilk_json_free(args);
                args = csilk_json_object();
            }
            bool allowed = true;
            if (local_approval) {
                char pkey[AI_APPROVAL_KEY_LEN] = {0};
                char reason[256] = {0};
                if (coding_exec_policy_needs_approval(
                        tool_name, args, sandbox, approval, NULL, pkey, sizeof(pkey), reason, sizeof(reason))) {
                    allowed = prompt_local_approval(tool_name, args_str, reason);
                }
            }
            if (!allowed) {
                result_json = strdup("{\"error\":\"approval_denied_by_local_runner\"}");
            } else {
                ai_tool_coding_exec_opts_t opts = {
                    .workspace_root = ws_real,
                    .sandbox_mode = sandbox,
                    .approval_policy = approval,
                    .tool_call_id = call_id ? call_id : "",
                    .runner_id = "",
                    .on_output_chunk = capture_chunk_cb,
                    .on_file_diff = capture_diff_cb,
                    .callback_udata = &cap,
                };
                result_json = ai_tools_execute_with_coding(
                    NULL, 1, 0, args, tool_name, NULL, NULL, &opts);
            }
            csilk_json_free(args);
        }

        if (job_id && job_id[0]) {
            char res_url[1024];
            snprintf(res_url,
                     sizeof(res_url),
                     "%s/api/runners/%s/jobs/%s/result",
                     server_url,
                     runner_id,
                     job_id);
            csilk_json_t* res_body = csilk_json_object();
            csilk_json_add_string(res_body, "result_json", result_json ? result_json : "{}");
            if (cap.output && cap.output[0]) {
                csilk_json_add_string(res_body, "output", cap.output);
            }
            if (cap.diff_text && cap.diff_text[0]) {
                csilk_json_add_string(res_body, "diff_path", cap.diff_path);
                csilk_json_add_string(res_body, "diff_text", cap.diff_text);
            }
            size_t rlen = 0;
            char*  rstr = csilk_json_serialize(res_body, &rlen);
            csilk_json_free(res_body);
            http_json_request("POST", res_url, owned_token, rstr, 15, NULL);
            free(rstr);
        }

        free(result_json);
        free(cap.output);
        free(cap.diff_text);
        csilk_json_free(parsed);
    }

    if (runner_id) {
        char del_url[1024];
        snprintf(del_url, sizeof(del_url), "%s/api/runners/%s", server_url, runner_id);
        http_json_request("DELETE", del_url, owned_token, NULL, 5, NULL);
        fprintf(stderr, "pico-agent runner unregistered: id=%s\n", runner_id);
        free(runner_id);
    }

    free(owned_token);
    curl_global_cleanup();
    return 0;
}
