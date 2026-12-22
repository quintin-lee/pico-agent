#pragma once
#include "csilk/csilk.h"
#include "common/ai_config.h"
#include <stddef.h>

/**
 * @file ai_service.h
 * @brief AI 大模型智能财务分析、流式对话、Function Calling 工具调用及工作流执行引擎
 */

/**
 * @brief 初始化 AI 引擎核心、加载系统/用户配置并注册默认 Function Calling 工具集
 * @param pool 数据库连接池
 */
void ai_init(csilk_db_pool_t* pool);

/**
 * @brief 释放并优雅关闭 AI 引擎资源
 */
void ai_shutdown(void);

/**
 * @brief 处理 AI 财务助理对话请求 (POST /api/ai/chat)
 * 支持 SSE (Server-Sent Events) 流式响应与多轮 Function Calling 自动执行
 * @param c HTTP 上下文
 */
void ai_chat_handler(csilk_ctx_t* c);

#include "application/ai/config_provider.h"

/**
 * @brief 获取当前快照预建的 csilk_ai_t 实例（需先 ai_config_acquire）。
 *        返回的实例随快照生命周期，acquire 持有期间保证有效。
 * @return csilk_ai_t* 实例指针或 NULL（未配置/实例创建失败）
 */
static inline csilk_ai_t*
ai_snapshot_ai_instance(const ai_config_t* cfg)
{
    return ai_config_get_ai_instance(cfg);
}

/**
 * @brief 执行深度财务诊断工作流并以 SSE 流式推送诊断报告
 *
 * @param c                    HTTP 上下文
 * @param user_id              用户 ID
 * @param session_id           对话会话 ID
 * @param workflow_title       工作流标题（如 "资产配置与流动性分析"）
 * @param structured_data_json 提取的结构化财务数据 JSON 字符串
 * @param user_prompt          用户发起工作流的展示提示（落库 ai_messages user 行；可 NULL）
 * @return int                 0 成功启动流式推送；-1 出错
 */
int ai_service_stream_report(csilk_ctx_t* c,
                             int64_t      user_id,
                             int64_t      session_id,
                             const char*  workflow_title,
                             const char*  structured_data_json,
                             const char*  user_prompt);

/**
 * @brief 执行深度财务诊断工作流（扩展版：支持隐私模式与外部取消标志）
 *
 * @param req_privacy_mode 请求级隐私模式覆盖（可 NULL）
 * @param cancel_token     调用方持有的协作取消标志（可 NULL）；非 NULL 时透传给 Runtime，
 *                         置位后停止后续轮次，避免重复模板报告叠加双写 DB
 * @return int  0 = 未配置可回退（无默认 provider/model/key，调用方应回退模板报告）
 *           1 = 模型流式报告成功（调用方应跳过模板回退与模板 DB 双写）
 *          -1 = 已开流后出错或取消（调用方不得再叠加二次模板报告/双写）
 */
int ai_service_stream_report_ex(csilk_ctx_t*   c,
                                int64_t        user_id,
                                int64_t        session_id,
                                const char*    workflow_title,
                                const char*    structured_data_json,
                                const char*    user_prompt,
                                const char*    req_privacy_mode,
                                volatile bool* cancel_token);
