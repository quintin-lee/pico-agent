#pragma once

/**
 * @file mcp_server_repo_impl.h
 * @brief Infrastructure-layer MCP server repository implementation header
 *
 * Implements all pure C repository contracts declared in domain/mcp/repository.h.
 * Performs persistence against an SQL database (SQLite/PostgreSQL).
 */

#include "domain/mcp/repository.h"
