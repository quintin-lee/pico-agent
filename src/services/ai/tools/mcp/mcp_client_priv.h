#pragma once

#include "services/ai/tools/mcp/mcp_client_internal.h"
#include "csilk/csilk.h"

char* mf_mcp_client_priv_build_request(const char* method, const csilk_json_t* params);
