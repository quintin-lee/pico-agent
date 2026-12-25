#pragma once

#include "services/ai/coding/mcp/coding_local_mcp_priv.h"

#include <stdbool.h>
#include <stddef.h>

const char* coding_lmcp_pool_priv_detect_auth_status(const mf_mcp_server_t* srv);
void        coding_lmcp_pool_priv_http_shutdown(void);
void        coding_lmcp_pool_priv_format_llm_name(const char* server_name,
                                                  const char* tool_name,
                                                  bool        force_hash,
                                                  unsigned    collision_seq,
                                                  char*       out,
                                                  size_t      out_cap);
