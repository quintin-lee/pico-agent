/**
 * @file loop_dispatch_seq_priv.h
 * @brief Internal helper declarations shared between loop_dispatch_seq.c and loop_dispatch_seq_coding.c.
 */
#pragma once
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/ai_tools.h"
#include <stdbool.h>
#include <stddef.h>

void loop_dispatch_seq_priv_build_coding_exec_opts(const ai_runtime_context_t*   ctx,
                                                   const ai_runtime_callbacks_t* cbs,
                                                   void*                         user_data,
                                                   const char*                   tool_call_id,
                                                   const char* extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS],
                                                   ai_tool_coding_exec_opts_t* out);

bool loop_dispatch_seq_priv_check_coding_approval(ai_runtime_context_t*         ctx,
                                                  const ai_runtime_callbacks_t* cbs,
                                                  void*                         user_data,
                                                  const csilk_ai_tool_call_t*   tc,
                                                  const csilk_json_t*           args,
                                                  size_t                        call_index,
                                                  const char*                   reason,
                                                  const char*                   prefix_key,
                                                  char*                         feedback,
                                                  size_t                        feedback_cap,
                                                  bool*                         out_escalated_approved);

char* loop_dispatch_seq_priv_run_coding_tool(csilk_db_pool_t*              pool,
                                             ai_runtime_context_t*         ctx,
                                             const ai_runtime_callbacks_t* cbs,
                                             void*                         user_data,
                                             const csilk_ai_tool_call_t*   tc,
                                             csilk_json_t*                 args,
                                             size_t                        call_index,
                                             const char*                   tc_id_copy,
                                             bool                          escalated_approved,
                                             int*                          out_executed);

void loop_dispatch_seq_priv_record_subagent_tokens(ai_runtime_context_t* ctx,
                                                   const char*           tool_name,
                                                   const char*           result_str);
