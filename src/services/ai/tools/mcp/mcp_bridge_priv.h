#pragma once

#include "services/ai/tools/dispatcher.h"
#include "services/ai/policy/risk.h"
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>

int   mcp_bridge_priv_copy_builtin_tools(csilk_ai_tool_t*       merged,
                                         const csilk_ai_tool_t* builtin,
                                         size_t                 builtin_count,
                                         size_t*                off);
char* mcp_bridge_priv_serialize_args(const csilk_json_t* args);
void  mcp_bridge_priv_record_audit(const ai_tool_context_t* ctx,
                                   const char*              tool_name,
                                   ai_risk_level_t          risk,
                                   bool                     is_err,
                                   int                      call_failed);
