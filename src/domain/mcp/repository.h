#pragma once
#include "common/pool_fwd.h"

/**
 * @file repository.h
 * @brief MCP 服务器仓储抽象契约接口 (Domain MCP Repository Contract)
 *
 * 纯 C 契约，入参出参仅允许领域实体与标量数值，严禁返回 JSON 节点或编写 SQL。
 * 由 infrastructure/repositories/mcp_server_repo_impl.c 实现。
 *
 * 返回值约定（与 tag 仓储一致）：
 *   - list/加载类：0 成功, -1 数据库错误
 *   - find 单条：0 成功查到, 1 不存在, -1 数据库错误
 *   - create：0 成功, -1 失败
 *   - update/delete：0 成功, 1 不存在, -1 数据库错误
 */

#include <stddef.h>
#include <stdint.h>
#include "domain/mcp/entity.h"

/**
 * @brief 工具缓存数量统计项（server_id -> COUNT(*)，一条 GROUP BY 查询产出）
 *
 * 供应用层 list 用例一次性取回所有服务器的工具数，替代逐 server 全量 load。
 */
typedef struct {
    int64_t server_id;
    size_t  count;
} mf_mcp_tool_count_t;

/**
 * @brief 查询指定用户的所有 MCP 服务器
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
 * @brief 根据 ID 查询单个 MCP 服务器
 * @return 0 成功查到, 1 不存在, -1 数据库错误
 */
int mf_mcp_server_repo_find_by_id(csilk_db_pool_t* db_pool, int64_t user_id, int64_t id, mf_mcp_server_t* out);

/**
 * @brief 持久化保存新 MCP 服务器
 * @return 0 成功, -1 失败
 */
int mf_mcp_server_repo_create(csilk_db_pool_t*                  db_pool,
                              int64_t                user_id,
                              const mf_mcp_server_t* s,
                              int64_t*               out_id);

/**
 * @brief 更新 MCP 服务器（全量更新可变字段）
 * @return 0 成功, 1 不存在, -1 数据库错误
 */
int mf_mcp_server_repo_update(csilk_db_pool_t* db_pool, int64_t user_id, int64_t id, const mf_mcp_server_t* s);

/**
 * @brief 更新 MCP 服务器的工具发现时间戳（discovered_at = CURRENT_TIMESTAMP）
 * @return 0 成功, -1 失败
 */
int mf_mcp_server_repo_touch_discovered(csilk_db_pool_t* db_pool, int64_t user_id, int64_t server_id);

/**
 * @brief 删除 MCP 服务器（级联删除其 mcp_server_tool 缓存行）
 * @return 0 成功, 1 不存在, -1 数据库错误
 */
int mf_mcp_server_repo_delete(csilk_db_pool_t* db_pool, int64_t user_id, int64_t id);

/**
 * @brief 释放由仓储分配的实体数组内存
 */
void mf_mcp_server_repo_free_list(mf_mcp_server_t* list, size_t count);

/* ---- mcp_server_tool 缓存操作 ---- */

/**
 * @brief 加载某服务器已缓存的工具 schema
 * @return 0 成功, -1 数据库错误
 */
int mf_mcp_server_tool_repo_load(csilk_db_pool_t*                  db_pool,
                                 int64_t                user_id,
                                 int64_t                server_id,
                                 mf_mcp_server_tool_t** out_list,
                                 size_t*                out_count);

/**
 * @brief 批量 upsert 工具 schema 缓存（先删该 server 旧缓存再插入）
 * @return 0 成功, -1 数据库错误
 */
int mf_mcp_server_tool_repo_upsert(csilk_db_pool_t*                       db_pool,
                                   int64_t                     user_id,
                                   int64_t                     server_id,
                                   const mf_mcp_server_tool_t* tools,
                                   size_t                      count);

/**
 * @brief 加载某用户名下所有已启用服务器 + 工具（供 bridge 合并 LLM 工具集用）
 * 简化：仅返回工具列表（qualified_name 已前缀化）。
 * @return 0 成功, -1 数据库错误
 */
int mf_mcp_server_tool_repo_load_for_user(csilk_db_pool_t*                  db_pool,
                                          int64_t                user_id,
                                          mf_mcp_server_tool_t** out_list,
                                          size_t*                out_count);

/**
 * @brief 释放工具实体数组内存
 */
void mf_mcp_server_tool_repo_free_list(mf_mcp_server_tool_t* list, size_t count);

/**
 * @brief 一条 GROUP BY 查询取回该用户所有服务器的工具缓存数量
 * @return 0 成功, -1 数据库错误；无缓存行时 out_pairs 为 NULL / out_count 为 0
 */
int mf_mcp_server_tool_repo_counts_for_user(csilk_db_pool_t*                 db_pool,
                                            int64_t               user_id,
                                            mf_mcp_tool_count_t** out_pairs,
                                            size_t*               out_count);

/**
 * @brief 释放 counts_for_user 返回的堆数组内存
 */
void mf_mcp_tool_counts_free(mf_mcp_tool_count_t* pairs, size_t count);
