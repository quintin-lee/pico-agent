#pragma once

#include "services/ai/tools/mask.h"
#include "services/ai/tools/tool_spec.h"
#include "csilk/csilk.h"

char* memory_tool_priv_serialize_with_privacy(csilk_json_t* obj, ai_privacy_mode_t mode);
char* memory_tool_priv_exec_search_past_sessions(const ai_tool_t*         tool,
                                                 const ai_tool_context_t* ctx,
                                                 const csilk_json_t*      args);
