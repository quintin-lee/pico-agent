#pragma once

#include "services/ai/coding/context/coding_types.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char*  output;
    size_t out_len;
    size_t out_cap;
    char   diff_path[PATH_MAX];
    char*  diff_text;
} runner_client_priv_capture_t;

long runner_client_priv_http_json_request(const char* method,
                                          const char* url,
                                          const char* bearer_token,
                                          const char* body_json,
                                          int         timeout_sec,
                                          char**      out_body);

void runner_client_priv_capture_chunk_cb(
    const char* call_id, const char* stream, const char* chunk, void* udata);

void runner_client_priv_capture_diff_cb(
    const char* call_id, const char* path, const char* diff_text, void* udata);

bool runner_client_priv_prompt_local_approval(
    const char* tool_name, const char* args_json, const char* reason);

void runner_client_priv_trim_trailing_slash(char* url);

char* runner_client_priv_login_for_token(
    const char* server_url, const char* username, const char* password);

char* runner_client_priv_register_runner(const char*          server_url,
                                         const char*          token,
                                         const char*          name,
                                         const char*          ws_real,
                                         ai_sandbox_mode_t    sandbox,
                                         ai_approval_policy_t approval,
                                         ai_sandbox_mode_t*   out_effective_sandbox);

void runner_client_priv_print_usage(void);
