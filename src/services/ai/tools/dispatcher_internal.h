#ifndef PICO_AGENT_AI_TOOL_DISPATCHER_INTERNAL_H
#define PICO_AGENT_AI_TOOL_DISPATCHER_INTERNAL_H

#include "csilk/csilk.h"
#include <stdbool.h>

/* Result classification helpers shared by the dispatcher and its internal
 * translation unit. ai_tool_result_is_error is declared in the public
 * dispatcher.h (mcp_bridge / coding_tools also consult it); only the
 * pure-error variant stays internal here. */

bool ai_tool_result_is_pure_error(const char* result_json);

#endif /* PICO_AGENT_AI_TOOL_DISPATCHER_INTERNAL_H */