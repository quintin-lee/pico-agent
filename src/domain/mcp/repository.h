#pragma once
#include "common/pool_fwd.h"

/**
 * @file repository.h
 * @brief MCP server repository abstract contract interface (Domain MCP Repository Contract)
 *
 * Pure C contract; inputs and outputs may only be domain entities and scalar values, never JSON nodes or SQL.
 * Implemented by infrastructure/repositories/mcp_server_repo_impl.c.
 *
 * Return value conventions (consistent with the tag repository):
 *   - list/load: 0 success, -1 database error
 *   - find single: 0 found, 1 not found, -1 database error
 *   - create: 0 success, -1 failure
 *   - update/delete: 0 success, 1 not found, -1 database error
 */

#include <stddef.h>
#include <stdint.h>
#include "domain/mcp/entity.h"

/**
 * @brief Tool cache count item (server_id -> COUNT(*), produced by one GROUP BY query)
 *
 * Lets the application-layer list use case fetch all servers' tool counts at once instead of a full load per server.
 */
typedef struct {
    int64_t server_id;
    size_t  count;
} mf_mcp_tool_count_t;

/**
 * @brief Query all MCP servers of a specified user
 */
int mf_mcp_server_repo_list(csilk_db_pool_t*             db_pool,
                            int64_t           user_id,
                            mf_mcp_server_t** out_list,
                            size_t*           out_count);

int mf_mcp_server_repo_list_paged(csilk_db_pool_t*             db_pool,
                                  int64_t           user_id,
                                  int64_t           page,
                                  int64_t           page_size,
                                  mf_mcp_server_t** out_list,
                                  size_t*           out_count,
                                  int64_t*          out_total);

/**
 * @brief Query a single MCP server by ID
 * @return 0 found, 1 not found, -1 database error
 */
int mf_mcp_server_repo_find_by_id(csilk_db_pool_t* db_pool, int64_t user_id, int64_t id, mf_mcp_server_t* out);

/**
 * @brief Persist a new MCP server
 * @return 0 success, -1 failure
 */
int mf_mcp_server_repo_create(csilk_db_pool_t*                  db_pool,
                              int64_t                user_id,
                              const mf_mcp_server_t* s,
                              int64_t*               out_id);

/**
 * @brief Update an MCP server (full update of mutable fields)
 * @return 0 success, 1 not found, -1 database error
 */
int mf_mcp_server_repo_update(csilk_db_pool_t* db_pool, int64_t user_id, int64_t id, const mf_mcp_server_t* s);

/**
 * @brief Update an MCP server's tool discovery timestamp (discovered_at = CURRENT_TIMESTAMP)
 * @return 0 success, -1 failure
 */
int mf_mcp_server_repo_touch_discovered(csilk_db_pool_t* db_pool, int64_t user_id, int64_t server_id);

/**
 * @brief Delete an MCP server (cascade-deletes its mcp_server_tool cache rows)
 * @return 0 success, 1 not found, -1 database error
 */
int mf_mcp_server_repo_delete(csilk_db_pool_t* db_pool, int64_t user_id, int64_t id);

/**
 * @brief Free an entity array allocated by the repository
 */
void mf_mcp_server_repo_free_list(mf_mcp_server_t* list, size_t count);

/* ---- mcp_server_tool cache operations ---- */

/**
 * @brief Load cached tool schemas of a server
 * @return 0 success, -1 database error
 */
int mf_mcp_server_tool_repo_load(csilk_db_pool_t*                  db_pool,
                                 int64_t                user_id,
                                 int64_t                server_id,
                                 mf_mcp_server_tool_t** out_list,
                                 size_t*                out_count);

/**
 * @brief Batch upsert tool schema cache (delete old cache for this server then insert)
 * @return 0 success, -1 database error
 */
int mf_mcp_server_tool_repo_upsert(csilk_db_pool_t*                       db_pool,
                                   int64_t                     user_id,
                                   int64_t                     server_id,
                                   const mf_mcp_server_tool_t* tools,
                                   size_t                      count);

/**
 * @brief Load all enabled servers + tools of a user (for bridge to merge LLM tool sets)
 * Simplification: returns only the tool list (qualified_name already prefixed).
 * @return 0 success, -1 database error
 */
int mf_mcp_server_tool_repo_load_for_user(csilk_db_pool_t*                  db_pool,
                                          int64_t                user_id,
                                          mf_mcp_server_tool_t** out_list,
                                          size_t*                out_count);

/**
 * @brief Free a tool entity array
 */
void mf_mcp_server_tool_repo_free_list(mf_mcp_server_tool_t* list, size_t count);

/**
 * @brief Fetch tool cache counts for all servers of a user in one GROUP BY query
 * @return 0 success, -1 database error; out_pairs is NULL / out_count is 0 when no cache rows
 */
int mf_mcp_server_tool_repo_counts_for_user(csilk_db_pool_t*                 db_pool,
                                            int64_t               user_id,
                                            mf_mcp_tool_count_t** out_pairs,
                                            size_t*               out_count);

/**
 * @brief Free the heap array returned by counts_for_user
 */
void mf_mcp_tool_counts_free(mf_mcp_tool_count_t* pairs, size_t count);
