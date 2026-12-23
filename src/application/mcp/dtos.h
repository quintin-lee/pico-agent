#pragma once

/**
 * @file dtos.h
 * @brief MCP server use-case result DTOs (MCP Application DTOs)
 */

#include <stdint.h>

/** Generic MCP server use-case result */
typedef struct {
    int  code;         /**< error code: 0=success, 1002=validation failed, 1003=not found */
    char message[256]; /**< error description */
} mf_mcp_usecase_result_t;
