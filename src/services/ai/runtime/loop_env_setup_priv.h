/**
 * @file loop_env_setup_priv.h
 * @brief Internal prompt-building declarations shared across loop_env_setup*.c.
 */
#pragma once
#include "services/ai/runtime/loop_internal.h"
#include <stdbool.h>

const char* loop_env_setup_priv_web_tools_prompt(void);

void loop_env_setup_priv_build_prompt_blocks(const ai_runtime_context_t* ctx,
                                             const loop_exec_env_t*      env,
                                             char**                      out_skills_l1,
                                             char**                      out_ws_prompt,
                                             char**                      out_subagents_l1,
                                             char**                      out_routing_hint,
                                             bool*                       out_has_web_tools);
