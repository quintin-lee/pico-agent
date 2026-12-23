#pragma once
#include "common/pool_fwd.h"

/**
 * @file usecases.h
 * @brief MCP server use-case interface declarations (MCP Application Use Cases)
 */

#include "csilk/csilk.h"
#include "application/mcp/commands.h"
#include "application/mcp/dtos.h"

/**
 * @brief Query all MCP servers of a user (including each server's cached tool count)
 */
int mf_mcp_usecase_list(csilk_db_pool_t* pool, int64_t user_id, csilk_json_t** out_list);

int mf_mcp_usecase_list_paged(csilk_db_pool_t*          pool,
                              int64_t        user_id,
                              int64_t        page,
                              int64_t        page_size,
                              csilk_json_t** out_list,
                              int64_t*       out_total);

/**
 * @brief Query a single MCP server
 * @return 0 on success, -1 on query error
 */
int mf_mcp_usecase_get(csilk_db_pool_t* pool, int64_t user_id, int64_t server_id, csilk_json_t** out_obj);

/**
 * @brief Create an MCP server
 */
int mf_mcp_usecase_create(csilk_db_pool_t*                      pool,
                          const mf_mcp_create_cmd_t* cmd,
                          int64_t*                   out_id,
                          mf_mcp_usecase_result_t*   out_res);

/**
 * @brief Update an MCP server
 */
int
mf_mcp_usecase_update(csilk_db_pool_t* pool, const mf_mcp_update_cmd_t* cmd, mf_mcp_usecase_result_t* out_res);

/**
 * @brief Delete an MCP server
 */
int
mf_mcp_usecase_delete(csilk_db_pool_t* pool, const mf_mcp_delete_cmd_t* cmd, mf_mcp_usecase_result_t* out_res);

/**
 * @brief Read a server's cached tool list (without refetching)
 */
int mf_mcp_usecase_tools(csilk_db_pool_t* pool, int64_t user_id, int64_t server_id, csilk_json_t** out_list);
