#pragma once

#include "services/ai/tools/tool_spec.h"
#include "csilk/csilk.h"

char* web_search_tool_priv_exec_fetch_webpage(const ai_tool_t*         tool,
                                              const ai_tool_context_t* ctx,
                                              const csilk_json_t*      args);
