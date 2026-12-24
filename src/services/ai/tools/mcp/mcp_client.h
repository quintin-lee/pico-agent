#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "csilk/csilk.h"
#include "domain/mcp/entity.h"

/**
 * @file mcp_client.h
 * @brief MCP remote tool source client (MCP Client) - M2
 *
 * Communicates with remote MCP servers via JSON-RPC 2.0 frames (streamable-HTTP or stdio).
 * Frame send/receive reuses csilk_mcp_msg_parse / csilk_mcp_msg_serialize.
 *
 * Transports:
 *  - HTTP: libcurl short connection (independent per call), JSON body, Mcp-Session-Id response header not persisted
 *  - STDIO: fork+execve spawns child, writes stdin, reads stdout, newline-framed; cleaned up on idle timeout
 */

#define MCP_IO_BUFFER_SIZE 4096
#define MCP_MAX_FRAME_SIZE (1 << 20) /* 1 MB */
#define MF_MCP_LLM_TOOL_NAME_MAX 64

/**
 * @brief Format an LLM-API-safe qualified MCP tool name (`^[a-zA-Z0-9_-]{1,64}$`).
 *        Uses `mcp__<serverId>__<sanitizedTool>`, appending `_<fnv32>` hash when > 64 chars.
 */
void mf_mcp_format_qualified_name(int64_t server_id, const char* tool_name, char* out, size_t out_cap);

typedef struct {
    char   buf[MCP_IO_BUFFER_SIZE];
    size_t head;
    size_t tail;
} mcp_io_reader_t;

typedef int (*mf_mcp_elicitation_cb_t)(const char* server_name,
                                       const char* params_json,
                                       char*       out_response_json,
                                       size_t      out_cap,
                                       void*       user_data);

/** MCP client handle (one per user per server, short-lived, created and torn down within a function) */
typedef struct {
    mf_mcp_server_t        server_storage; /* Hold a deep copy of the server config to prevent dangling stack pointers after pooling (UAF) */
    const mf_mcp_server_t* server;
    char*                  session_id;     /* HTTP: Mcp-Session-Id; NULL for stdio */
    int                    read_fd;        /* stdio: child stdout read end */
    int                    write_fd;       /* stdio: child stdin write end */
    int                    err_fd;         /* stdio: child stderr read end; -1 means none */
    pid_t                  child_pid;      /* stdio child process; 0 = http */
    mcp_io_reader_t        framer;         /* Block-buffered reader */
    const volatile bool*   cancel_token;   /* Optional cooperative cancellation flag (must be set to NULL before returning to pool) */
    mf_mcp_elicitation_cb_t elicitation_cb;
    void*                  elicitation_udata;
    int                    last_http_status;
    char                   last_www_authenticate[512];
    char                   oauth_bearer[1024];
    char                   last_error[1024];
} mf_mcp_client_t;

void mf_mcp_client_set_cancel_token(mf_mcp_client_t* c, const volatile bool* cancel_token);
void mf_mcp_client_set_elicitation_handler(mf_mcp_client_t*        c,
                                           mf_mcp_elicitation_cb_t cb,
                                           void*                   user_data);
void mf_mcp_client_set_oauth_bearer(mf_mcp_client_t* c, const char* token);

/**
 * @brief Send an initialize handshake to the remote MCP server.
 * @return 0 on success, -1 on failure (reason written to out_err)
 */
int mf_mcp_client_initialize(mf_mcp_client_t* c, char* out_err, size_t err_sz);

/**
 * @brief Call remote tools/list and return an array of tool schema cache entities (caller frees).
 * @param out_tools [out] heap-allocated mf_mcp_server_tool_t* array
 * @param out_count [out] number of tools
 * @return 0 on success, -1 on failure
 */
int mf_mcp_client_list_tools(mf_mcp_client_t*       c,
                             int64_t                server_id,
                             int64_t                user_id,
                             mf_mcp_server_tool_t** out_tools,
                             size_t*                out_count);

/**
 * @brief Call remote tools/call and return the result (heap-allocated JSON string, caller frees).
 * @param tool_name  raw remote tool name (without prefix)
 * @param args       tool arguments JSON string
 * @return result JSON string (heap-allocated, caller frees), or NULL (error written to out_err)
 */
char* mf_mcp_client_call_tool(
    mf_mcp_client_t* c, const char* tool_name, const char* args_json, char* out_err, size_t err_sz);

/**
 * @brief Send an arbitrary MCP JSON-RPC method request and return the serialized result JSON string (caller frees).
 */
char* mf_mcp_client_request(mf_mcp_client_t*    c,
                            const char*         method,
                            const csilk_json_t* params,
                            char*               out_err,
                            size_t              err_sz);

char* mf_mcp_client_list_resources(mf_mcp_client_t* c, char* out_err, size_t err_sz);

char* mf_mcp_client_list_resource_templates(mf_mcp_client_t* c, char* out_err, size_t err_sz);

char* mf_mcp_client_read_resource(mf_mcp_client_t* c,
                                  const char*      uri,
                                  char*            out_err,
                                  size_t           err_sz);

/* ---- Handle lifecycle ---- */

/**
 * @brief Create an MCP client handle (based on server config; stdio not spawned yet, deferred to first frame)
 */
mf_mcp_client_t* mf_mcp_client_new(const mf_mcp_server_t* server);

/**
 * @brief Free a client handle (stdio child cleaned up in two stages SIGTERM->SIGKILL)
 */
void mf_mcp_client_free(mf_mcp_client_t* c);

/**
 * @brief Check whether a custom env var key name falls in the env_json blacklist/sensitive-word blocklist
 */
bool mf_mcp_env_key_is_blocked(const char* key);

/**
 * @brief Check whether an inherited "KEY=VAL" environment entry is sensitive or dangerous
 */
bool mf_mcp_is_sensitive_env(const char* entry);
