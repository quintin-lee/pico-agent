#pragma once

#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/tools/coding_tools_priv.h"

csilk_json_t* coding_tools_agent_priv_info_to_json(const coding_subagent_info_t* info,
                                                   const char*                   summary);
