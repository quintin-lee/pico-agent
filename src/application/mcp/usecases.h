#pragma once
#include "common/pool_fwd.h"

/**
 * @file usecases.h
 * @brief MCP 服务器用例接口声明 (MCP Application Use Cases)
 */

#include "csilk/csilk.h"
#include "application/mcp/commands.h"
#include "application/mcp/dtos.h"

/**
 * @brief 查询用户所有 MCP 服务器（含每个服务器的工具缓存数量）
 */
int mf_mcp_usecase_list(csilk_db_pool_t* pool, int64_t user_id, csilk_json_t** out_list);

int mf_mcp_usecase_list_paged(csilk_db_pool_t*          pool,
                              int64_t        user_id,
                              int64_t        page,
                              int64_t        page_size,
                              csilk_json_t** out_list,
                              int64_t*       out_total);

/**
 * @brief 查询单个 MCP 服务器
 * @return 0 成功, -1 查询错误
 */
int mf_mcp_usecase_get(csilk_db_pool_t* pool, int64_t user_id, int64_t server_id, csilk_json_t** out_obj);

/**
 * @brief 创建 MCP 服务器
 */
int mf_mcp_usecase_create(csilk_db_pool_t*                      pool,
                          const mf_mcp_create_cmd_t* cmd,
                          int64_t*                   out_id,
                          mf_mcp_usecase_result_t*   out_res);

/**
 * @brief 更新 MCP 服务器
 */
int
mf_mcp_usecase_update(csilk_db_pool_t* pool, const mf_mcp_update_cmd_t* cmd, mf_mcp_usecase_result_t* out_res);

/**
 * @brief 删除 MCP 服务器
 */
int
mf_mcp_usecase_delete(csilk_db_pool_t* pool, const mf_mcp_delete_cmd_t* cmd, mf_mcp_usecase_result_t* out_res);

/**
 * @brief 读取某服务器已缓存的工具列表（不重拉）
 */
int mf_mcp_usecase_tools(csilk_db_pool_t* pool, int64_t user_id, int64_t server_id, csilk_json_t** out_list);
