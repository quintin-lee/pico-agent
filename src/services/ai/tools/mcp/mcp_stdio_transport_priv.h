#pragma once

#include "services/ai/tools/mcp/mcp_client_internal.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void   mcp_stdio_set_err(char* out_err, size_t err_sz, const char* fmt, ...);
char** mcp_stdio_build_argv(const mf_mcp_server_t* s, size_t* out_argc);
char** mcp_stdio_build_envp(const mf_mcp_server_t* s, size_t* out_envc, size_t* out_basec);
void   mcp_stdio_free_envp(char** envp, size_t base_count, size_t total_count);
bool   mcp_stdio_drain_stderr_nonblocking(mf_mcp_client_t* c);
bool   mcp_stdio_is_cancelled(const mf_mcp_client_t* c);
int    mcp_stdio_write_all_cancel(int                    fd,
                                  const char*            data,
                                  size_t                 len,
                                  int64_t                deadline_ms,
                                  const mf_mcp_client_t* c,
                                  char*                  out_err,
                                  size_t                 err_sz);
bool   mcp_stdio_is_jsonrpc_notification(const char* line);
bool   mcp_stdio_extract_req_id(const char* json_line, char* out_id, size_t cap);
bool   mcp_stdio_handle_non_matching_frame(mf_mcp_client_t* c,
                                           const char*      line,
                                           const char*      expected_id,
                                           int64_t          deadline_ms);
int    mcp_stdio_pipe_cloexec(int fds[2]);
