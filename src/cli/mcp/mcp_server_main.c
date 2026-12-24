#include "cli/mcp/mcp_server_priv.h"
#include "cli/exec/coding_cli.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"

#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/runtime/loop.h"

#include "csilk/csilk.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
pico_mcp_server_run(int argc, char** argv)
{
    mcp_srv_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    snprintf(opts.default_cwd, sizeof(opts.default_cwd), ".");
    opts.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    opts.approval = AI_APPROVAL_ON_REQUEST;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            fprintf(stderr,
                    "Usage: pico-agent mcp-server [options]\n"
                    "Options:\n"
                    "  -C, --cwd <dir>        Default workspace directory\n"
                    "  --config <path>        AI provider config JSON\n"
                    "  -s, --sandbox <mode>   read-only | workspace-write | danger-full-access\n"
                    "  -a, --approval <pol>   untrusted | on-request | on-failure | never\n"
                    "  -m, --model <name>     Default model override\n"
                    "  --provider <id>        Default provider override\n"
                    "  -p, --profile <name>   Default config profile\n");
            return 0;
        } else if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0 || strcmp(a, "--cd") == 0) &&
                   i + 1 < argc) {
            snprintf(opts.default_cwd, sizeof(opts.default_cwd), "%s", argv[++i]);
        } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            snprintf(opts.config_path, sizeof(opts.config_path), "%s", argv[++i]);
        } else if ((strcmp(a, "-s") == 0 || strcmp(a, "--sandbox") == 0) && i + 1 < argc) {
            opts.sandbox = ai_sandbox_mode_from_string(argv[++i]);
            opts.has_sandbox = true;
        } else if ((strcmp(a, "-a") == 0 || strcmp(a, "--approval") == 0) && i + 1 < argc) {
            opts.approval = ai_approval_policy_from_string(argv[++i]);
            opts.has_approval = true;
        } else if ((strcmp(a, "-m") == 0 || strcmp(a, "--model") == 0) && i + 1 < argc) {
            snprintf(opts.model, sizeof(opts.model), "%s", argv[++i]);
        } else if (strcmp(a, "--provider") == 0 && i + 1 < argc) {
            snprintf(opts.provider, sizeof(opts.provider), "%s", argv[++i]);
        } else if ((strcmp(a, "-p") == 0 || strcmp(a, "--profile") == 0) && i + 1 < argc) {
            snprintf(opts.profile, sizeof(opts.profile), "%s", argv[++i]);
        } else {
            fprintf(stderr, "mcp-server: unknown option: %s\n", a);
            return 1;
        }
    }

    char err_buf[256] = {0};
    if (pico_local_runtime_init(opts.config_path[0] ? opts.config_path : NULL,
                                err_buf,
                                sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: %s\n", err_buf[0] ? err_buf : "local runtime init failed");
        return 1;
    }

    char*   line = NULL;
    size_t  cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0) {
            continue;
        }
        csilk_json_t* msg = csilk_json_parse(line);
        if (!msg || !csilk_json_is_object(msg)) {
            csilk_json_free(msg);
            mcp_send_error(NULL, -32700, "parse error");
            continue;
        }
        const csilk_json_t* id_node = csilk_json_get(msg, "id");
        const char*         method = csilk_json_get_string(msg, "method");
        const csilk_json_t* params = csilk_json_get_object(msg, "params");

        if (!method || !method[0]) {
            csilk_json_free(msg);
            continue;
        }
        /* Notifications have no id and expect no response */
        if (!id_node || strcmp(method, "notifications/initialized") == 0 ||
            strncmp(method, "notifications/", 14) == 0) {
            if (strcmp(method, "notifications/cancelled") == 0 && params) {
                char req_key[128] = {0};
                mcp_id_node_key(csilk_json_get(params, "requestId"), req_key, sizeof(req_key));
                pthread_mutex_lock(&mcp_s_call_lock);
                if (mcp_s_call_running &&
                    (!req_key[0] || strcmp(req_key, mcp_s_active_id) == 0)) {
                    mcp_s_call_cancel = true;
                }
                pthread_mutex_unlock(&mcp_s_call_lock);
            }
            csilk_json_free(msg);
            continue;
        }

        if (strcmp(method, "initialize") == 0) {
            csilk_json_t* res = csilk_json_object();
            csilk_json_add_string(res, "protocolVersion", "2024-11-05");
            csilk_json_t* caps = csilk_json_object();
            csilk_json_add_object(caps, "tools", csilk_json_object());
            csilk_json_add_object(caps, "logging", csilk_json_object());
            csilk_json_add_object(caps, "prompts", csilk_json_object());
            csilk_json_add_object(caps, "resources", csilk_json_object());
            csilk_json_add_object(res, "capabilities", caps);
            csilk_json_t* info = csilk_json_object();
            csilk_json_add_string(info, "name", "pico-agent-mcp-server");
            csilk_json_add_string(info, "version", "1.0.0");
            csilk_json_add_object(res, "serverInfo", info);
            mcp_send_result(id_node, res);
        } else if (strcmp(method, "ping") == 0) {
            mcp_send_result(id_node, csilk_json_object());
        } else if (strcmp(method, "logging/setLevel") == 0) {
            mcp_send_result(id_node, csilk_json_object());
        } else if (strcmp(method, "tools/list") == 0) {
            mcp_send_result(id_node, mcp_build_tools_list_result());
        } else if (strcmp(method, "tools/call") == 0) {
            pthread_mutex_lock(&mcp_s_call_lock);
            if (mcp_s_call_thread_valid && !mcp_s_call_running) {
                pthread_t prev = mcp_s_call_thread;
                mcp_s_call_thread_valid = false;
                pthread_mutex_unlock(&mcp_s_call_lock);
                pthread_join(prev, NULL);
                pthread_mutex_lock(&mcp_s_call_lock);
            }
            if (mcp_s_call_running) {
                pthread_mutex_unlock(&mcp_s_call_lock);
                mcp_send_error(id_node, -32001, "another tools/call is already running");
            } else {
                mcp_call_job_t* job = (mcp_call_job_t*)calloc(1, sizeof(*job));
                if (!job) {
                    pthread_mutex_unlock(&mcp_s_call_lock);
                    mcp_send_error(id_node, -32000, "out of memory");
                } else {
                    job->opts = opts;
                    job->id_node = csilk_json_copy((csilk_json_t*)id_node);
                    job->params = params ? csilk_json_copy((csilk_json_t*)params) : NULL;
                    mcp_s_call_cancel = false;
                    mcp_s_call_running = true;
                    mcp_id_node_key(id_node, mcp_s_active_id, sizeof(mcp_s_active_id));
                    if (pthread_create(&mcp_s_call_thread, NULL, mcp_tools_call_worker, job) == 0) {
                        mcp_s_call_thread_valid = true;
                        pthread_mutex_unlock(&mcp_s_call_lock);
                    } else {
                        mcp_s_call_running = false;
                        mcp_s_active_id[0] = '\0';
                        pthread_mutex_unlock(&mcp_s_call_lock);
                        csilk_json_free(job->id_node);
                        csilk_json_free(job->params);
                        free(job);
                        mcp_send_error(id_node, -32000, "failed to spawn tools/call worker");
                    }
                }
            }
        } else if (strcmp(method, "prompts/list") == 0) {
            mcp_handle_prompts_list(&opts, id_node);
        } else if (strcmp(method, "prompts/get") == 0) {
            mcp_handle_prompts_get(&opts, id_node, params);
        } else if (strcmp(method, "resources/list") == 0) {
            mcp_handle_resources_list(id_node);
        } else if (strcmp(method, "resources/templates/list") == 0) {
            mcp_handle_resources_templates_list(id_node);
        } else if (strcmp(method, "resources/read") == 0) {
            mcp_handle_resources_read(&opts, id_node, params);
        } else {
            mcp_send_error(id_node, -32601, "method not found");
        }
        csilk_json_free(msg);
    }

    free(line);
    pthread_mutex_lock(&mcp_s_call_lock);
    bool join_last = mcp_s_call_thread_valid;
    pthread_t last_thr = mcp_s_call_thread;
    mcp_s_call_thread_valid = false;
    mcp_s_call_cancel = true;
    pthread_mutex_unlock(&mcp_s_call_lock);
    if (join_last) {
        pthread_join(last_thr, NULL);
    }
    pico_local_runtime_shutdown();
    return 0;
}
