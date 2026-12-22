/**
 * @file repository.h
 * @brief AI 域仓储契约接口 (Domain AI Repository Interface) — pico-agent 精简版
 *
 * 仅保留与 AI 会话/消息/草稿执行标记相关的通用契约；
 * 领域业务查询由各业务平台自行扩展。
 */

#pragma once
#include "common/pool_fwd.h"

#include "csilk/csilk.h"
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief 将包含 draft_token 的最近一条助手消息标记为已执行（content/tool_calls 状态改写）
 * @return 0 成功（含未找到消息的 no-op）；-1 参数错误
 */
int mf_ai_repo_mark_draft_executed(csilk_db_pool_t* pool, int64_t user_id, const char* draft_token);
