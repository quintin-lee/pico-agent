#pragma once

#include "services/ai/tools/mcp/mcp_client.h"
#include "services/ai/tools/mcp/mcp_config.h"
#include "domain/mcp/rules.h"
#include "common/http_safety.h"
#include "infrastructure/config/secret.h"
#include "csilk/core/server/server.h"
#include <curl/curl.h>

#define MF_MCP_TOOL_SCHEMA_MAX 16384

char* mf_mcp_http_call(mf_mcp_client_t*    c,
                       const char*         request_json,
                       long                timeout_ms,
                       struct curl_slist** out_headers,
                       char*               out_err,
                       size_t              err_sz,
                       int*                out_http_code);

char* mf_mcp_stdio_call(mf_mcp_client_t* c, const char* request_json, char* out_err, size_t err_sz);
bool  mf_mcp_is_sensitive_env(const char* entry);
int64_t mf_mcp_monotonic_ms(void);
int     mf_mcp_stdio_write_all(
        int fd, const char* data, size_t len, int64_t deadline_ms, char* out_err, size_t err_sz);
