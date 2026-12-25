#pragma once

#include "cli/app_server/app_server_priv.h"

typedef enum {
    RPC_ASYNC_COMMAND_EXEC = 0,
    RPC_ASYNC_SESSION_COMPACT,
    RPC_ASYNC_MCP_TEST,
    RPC_ASYNC_MCP_TOOL_CALL,
    RPC_ASYNC_MCP_RESOURCE_READ,
    RPC_ASYNC_MCP_RESOURCES,
    RPC_ASYNC_MCP_READ_RESOURCE,
    RPC_ASYNC_SUBAGENT_SPAWN,
    RPC_ASYNC_SUBAGENT_SEND,
    RPC_ASYNC_GIT_DIFF,
    RPC_ASYNC_DOCTOR_RUN
} rpc_async_kind_t;

void app_srv_spawn_async_rpc(app_server_t*       srv,
                             const csilk_json_t* id_node,
                             const csilk_json_t* params,
                             rpc_async_kind_t    kind);
