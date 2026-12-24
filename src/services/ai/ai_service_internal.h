#pragma once

#include "services/ai/ai_service.h"
#include "services/ai/ai_tools.h"
#include "services/ai/model/provider.h"
#include "services/ai/model/vision.h"
#include "services/ai/runtime/runtime.h"
#include "services/ai/memory/summary.h"
#include "services/ai/memory/user_memory.h"
#include "application/ai/config_provider.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "infrastructure/repositories/ai_settings_repo_impl.h"
#include "common/ai_config.h"
#include "common/ai_trace.h"
#include "common/db.h"
#include "common/response.h"
#include "common/ctx.h"
#include "csilk/drivers/ai.h"
#include "common/sse.h"
#include "infrastructure/config/key_manager.h"
#include "infrastructure/config/secret.h"
#include "csilk/core/server/server.h"
#include "services/ai/runtime/fast_json.h"
#include "services/ai/tools/mcp/mcp_stdio_pool.h"
#include "services/ai/tools/mask.h"
#include "services/ai/coding/context/coding_types.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    csilk_ctx_t*    ctx;
    struct timespec last_send_time;
    int             sse_initialized;
    ai_trace_t*     trace;
    csilk_arena_t*  arena;
    int64_t         user_id;
    int64_t         session_id;
    /** Client-disconnect cooperative cancellation flag: set on any SSE write failure so Runtime stops subsequent turns */
    volatile bool* cancel_token;
} sse_bridge_t;

void mf_ai_sse_bridge_text_chunk(const char* delta, void* udata);
void mf_ai_sse_bridge_thinking_chunk(const char* delta, void* udata);
void
mf_ai_sse_bridge_tool_call(const char* id, const char* name, const char* args_json, void* udata);
void mf_ai_sse_bridge_tool_result(const char* id,
                                  const char* name,
                                  const char* result_json,
                                  void*       udata);
void mf_ai_sse_bridge_error(const ai_runtime_status_t* status, void* udata);
void mf_ai_sse_bridge_done(const ai_runtime_stats_t* stats, void* udata);
void mf_ai_sse_bridge_message_persisted(const char* role, int64_t message_id, void* udata);
void mf_ai_sse_bridge_tool_output(const char* call_id,
                                  const char* stream,
                                  const char* chunk,
                                  void*       udata);
void mf_ai_sse_bridge_file_diff(const char* call_id,
                                const char* path,
                                const char* diff_text,
                                void*       udata);
int mf_ai_sse_bridge_approval_request(const ai_approval_request_t* req,
                                      ai_approval_decision_t*      out_decision,
                                      char*                        out_feedback,
                                      size_t                       feedback_cap,
                                      void*                        udata);

bool mf_ai_history_tail_matches_user(const csilk_json_t* history, const char* content);
void mf_ai_trace_populate_input_messages(ai_trace_t*         trace,
                                         const char*         system_prompt,
                                         const char*         runtime_ctx_buf,
                                         const csilk_json_t* history,
                                         const char*         append_user_content);
