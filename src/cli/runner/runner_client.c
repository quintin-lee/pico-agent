#include "cli/runner/runner_client.h"
#include "cli/runner/runner_client_priv.h"

#include "services/ai/ai_tools.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/policy/permission.h"
#include "services/ai/tools/registry.h"

#include <curl/curl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_runner_stop = 0;

static void
runner_sig_handler(int sig)
{
    (void)sig;
    g_runner_stop = 1;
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
            runner_client_priv_print_usage();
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
        runner_client_priv_print_usage();
        return 1;
    }
    char server_url[512];
    snprintf(server_url, sizeof(server_url), "%s", server_raw);
    runner_client_priv_trim_trailing_slash(server_url);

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
        owned_token = runner_client_priv_login_for_token(server_url, username, password);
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
    char* runner_id = runner_client_priv_register_runner(
        server_url, owned_token, name, ws_real, sandbox, approval, &eff_sb);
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
        if (!runner_id) {
            ai_sandbox_mode_t re_eff_sb = sandbox;
            runner_id = runner_client_priv_register_runner(
                server_url, owned_token, name, ws_real, sandbox, approval, &re_eff_sb);
            if (!runner_id) {
                sleep(backoff_sec);
                if (backoff_sec < 5) {
                    backoff_sec++;
                }
                continue;
            }
            if (re_eff_sb < sandbox) {
                sandbox = re_eff_sb;
            }
            backoff_sec = 1;
        }
        char poll_url[1024];
        char poll_body[64];
        snprintf(poll_url, sizeof(poll_url), "%s/api/runners/%s/poll", server_url, runner_id);
        snprintf(poll_body, sizeof(poll_body), "{\"wait_ms\":%d}", poll_ms);

        char* resp_str = NULL;
        long  code = runner_client_priv_http_json_request(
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
            runner_id = runner_client_priv_register_runner(
                server_url, owned_token, name, ws_real, sandbox, approval, &re_eff_sb);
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
        const char* req_sb_s = csilk_json_get_string(job, "requested_sandbox");
        ai_sandbox_mode_t job_sb = sandbox;
        if (req_sb_s && req_sb_s[0]) {
            ai_sandbox_mode_t parsed_sb = ai_sandbox_mode_from_string(req_sb_s);
            if (parsed_sb < job_sb) {
                job_sb = parsed_sb;
            }
        }

        runner_client_priv_capture_t cap = {0};
        char*                        result_json = NULL;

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
                        tool_name, args, job_sb, approval, NULL, pkey, sizeof(pkey), reason, sizeof(reason))) {
                    allowed = runner_client_priv_prompt_local_approval(tool_name, args_str, reason);
                }
            }
            if (!allowed) {
                result_json = strdup("{\"error\":\"approval_denied_by_local_runner\"}");
            } else {
                ai_tool_coding_exec_opts_t opts = {
                    .workspace_root = ws_real,
                    .sandbox_mode = job_sb,
                    .approval_policy = approval,
                    .tool_call_id = call_id ? call_id : "",
                    .runner_id = "",
                    .on_output_chunk = runner_client_priv_capture_chunk_cb,
                    .on_file_diff = runner_client_priv_capture_diff_cb,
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
            runner_client_priv_http_json_request("POST", res_url, owned_token, rstr, 15, NULL);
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
        runner_client_priv_http_json_request("DELETE", del_url, owned_token, NULL, 5, NULL);
        fprintf(stderr, "pico-agent runner unregistered: id=%s\n", runner_id);
        free(runner_id);
    }

    free(owned_token);
    curl_global_cleanup();
    return 0;
}
