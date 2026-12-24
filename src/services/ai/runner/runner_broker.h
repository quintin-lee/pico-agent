#pragma once

#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_types.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char                 runner_id[64];
    int64_t              user_id;
    char                 name[128];
    char                 hostname[128];
    char                 os[64];
    char                 workspace_root[4096];
    char                 workspace_context[16384];
    ai_sandbox_mode_t    sandbox_mode;
    ai_approval_policy_t approval_policy;
    int64_t              registered_at;
    int64_t              last_seen_at;
    bool                 online;
} runner_info_t;

void runner_broker_init(void);
void runner_broker_shutdown(void);
void runner_broker_set_max_concurrent_polls(int max_polls);

ai_sandbox_mode_t runner_broker_max_sandbox_mode(void);

int runner_broker_register(int64_t              user_id,
                           const char*          name,
                           const char*          hostname,
                           const char*          os,
                           const char*          workspace_root,
                           const char*          workspace_context,
                           ai_sandbox_mode_t    sandbox_mode,
                           ai_approval_policy_t approval_policy,
                           char*                out_runner_id,
                           size_t               id_cap);

csilk_json_t* runner_broker_list_for_user(int64_t user_id);

int runner_broker_get(int64_t user_id, const char* runner_id, runner_info_t* out_info);

int runner_broker_unregister(int64_t user_id, const char* runner_id);

/**
 * @brief Enqueue a coding tool job on a remote runner and block until result, cancel, or timeout.
 */
int runner_broker_dispatch_tool(
    int64_t              user_id,
    const char*          runner_id,
    const char*          call_id,
    const char*          tool_name,
    const char*          args_json,
    ai_sandbox_mode_t    requested_sandbox,
    const volatile bool* cancel_token,
    int                  timeout_ms,
    void (*on_chunk)(const char* call_id, const char* stream, const char* chunk, void* udata),
    void (*on_diff)(const char* call_id, const char* path, const char* diff_text, void* udata),
    void*  cb_udata,
    char** out_result_json);

/**
 * @brief Long-poll for the next queued job for a runner owned by user_id.
 * @return 0 on success (with *out_job_json possibly NULL on heartbeat timeout), -1 if runner missing/unauthorized.
 */
int runner_broker_poll_job(int64_t     user_id,
                           const char* runner_id,
                           int         wait_ms,
                           char**      out_job_json);

int runner_broker_complete_job(int64_t     user_id,
                               const char* runner_id,
                               const char* job_id,
                               const char* result_json,
                               const char* output_text,
                               const char* diff_path,
                               const char* diff_text);

/**
 * @brief Block waiting for a cloud UI response to an approval request.
 */
int runner_approval_wait(int64_t                      user_id,
                         int64_t                      session_id,
                         const ai_approval_request_t* req,
                         const volatile bool*         cancel_token,
                         int                          timeout_ms,
                         ai_approval_decision_t*      out_decision,
                         char*                        out_feedback,
                         size_t                       feedback_cap);

int runner_approval_respond(int64_t                user_id,
                            const char*            request_id,
                            ai_approval_decision_t decision,
                            const char*            feedback);

#ifdef __cplusplus
}
#endif
