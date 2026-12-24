#pragma once

#include "cli/mcp/mcp_server.h"
#include "cli/exec/coding_cli.h"
#include "cli/session/coding_session.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/tool_spec.h"

#include <pthread.h>
#include <stdbool.h>

/* Cross-TU shared state (defined in mcp_server.c) */
extern pthread_mutex_t  mcp_s_stdout_lock;
extern pthread_mutex_t  mcp_s_call_lock;
extern bool             mcp_s_call_running;
extern volatile bool    mcp_s_call_cancel;
extern char             mcp_s_active_id[128];
extern pthread_t        mcp_s_call_thread;
extern bool             mcp_s_call_thread_valid;

typedef struct {
    char                default_cwd[PATH_MAX];
    char                config_path[512];
    char                model[128];
    char                provider[64];
    char                reasoning_effort[32];
    char                profile[64];
    ai_sandbox_mode_t   sandbox;
    bool                has_sandbox;
    ai_approval_policy_t approval;
    bool                has_approval;
    const char*         extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t              extra_writable_dir_count;
    bool                codex_events;
} mcp_srv_opts_t;

typedef struct {
    char                session_id[64];
    const csilk_json_t* progress_token;
    int                 step;
} mcp_prog_ctx_t;

typedef struct {
    mcp_srv_opts_t opts;
    csilk_json_t*  id_node;
    csilk_json_t*  params;
} mcp_call_job_t;

/* mcp_server.c */
void  mcp_id_node_key(const csilk_json_t* id_node, char* out, size_t cap);
void  mcp_send_json_line(const csilk_json_t* obj);
void  mcp_send_result(const csilk_json_t* id_node, csilk_json_t* result);
void  mcp_send_error(const csilk_json_t* id_node, int code, const char* msg);
void  mcp_emit_event(mcp_prog_ctx_t* pc, const char* kind, const char* detail);
void  mcp_on_tool_call(const char* id, const char* name, const char* args_json, void* udata);
void  mcp_on_tool_result(const char* id, const char* name, const char* result_json, void* udata);
void  mcp_send_notification(const char* method, csilk_json_t* params);

/* mcp_server_handlers.c */
void         mcp_handle_prompts_list(const mcp_srv_opts_t* opts, const csilk_json_t* id_node);
void         mcp_handle_prompts_get(const mcp_srv_opts_t* opts,
                                   const csilk_json_t*     id_node,
                                   const csilk_json_t*     params);
void         mcp_handle_resources_list(const csilk_json_t* id_node);
void         mcp_handle_resources_read(const mcp_srv_opts_t* opts,
                                      const csilk_json_t*    id_node,
                                      const csilk_json_t*    params);
void         mcp_handle_resources_templates_list(const csilk_json_t* id_node);

/* mcp_server_tools.c */
csilk_json_t* mcp_build_tools_list_result(void);
void          mcp_handle_tools_call(const mcp_srv_opts_t* opts,
                                    const csilk_json_t*    id_node,
                                    const csilk_json_t*    params);
void*         mcp_tools_call_worker(void* arg);
