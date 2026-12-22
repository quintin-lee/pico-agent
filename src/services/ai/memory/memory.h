#pragma once
#include "csilk/csilk.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 估算文本大致占用的 Token 数（ASCII 约 4 字符/token，CJK 多字节字符约 1 字符/token）
 */
int ai_memory_estimate_tokens(const char* text);

/**
 * @brief 构建受控上下文消息数组，并在条数滑动窗口基础上按 Token 预算反向保留最新历史
 */
csilk_json_t* ai_memory_build_messages_budgeted(const char*         system_prompt,
                                                const csilk_json_t* history_messages,
                                                const char*         user_prompt,
                                                int                 max_history,
                                                int                 max_tokens,
                                                const char*         summary_text,
                                                const char*         runtime_context);

/**
 * @brief 构建送入大模型的受控上下文消息数组
 *
 * 保证：
 * 1. 必定包含 system prompt（居首）；
 * 2. 若 runtime_context 非空，注入为紧随 system prompt 的非持久化动态上下文；
 * 3. 若 summary_text 非空，注入为历史摘要 system 消息；
 * 4. 对历史消息按 max_history 进行尾部滑动窗口截取；
 * 5. 追加当前 user_prompt（若非空）。
 *
 * @param system_prompt 系统设定提示词
 * @param history_messages 会话历史消息数组
 * @param user_prompt 当前轮次用户输入（可为空）
 * @param max_history 最大保留历史条数
 * @param summary_text 历史摘要文本（可为空或 NULL）
 * @param runtime_context 当前轮次动态运行时上下文（如页面上下文，可为空或 NULL）
 * @return 组装好的 messages JSON 数组（需调用方 csilk_json_free 释放）
 */
csilk_json_t* ai_memory_build_messages_with_context(const char*         system_prompt,
                                                    const csilk_json_t* history_messages,
                                                    const char*         user_prompt,
                                                    int                 max_history,
                                                    const char*         summary_text,
                                                    const char*         runtime_context);

/**
 * @brief 构建送入大模型的受控上下文消息数组（无动态运行时上下文的兼容入口）
 */
csilk_json_t* ai_memory_build_messages(const char*         system_prompt,
                                       const csilk_json_t* history_messages,
                                       const char*         user_prompt,
                                       int                 max_history,
                                       const char*         summary_text);

#ifdef __cplusplus
}
#endif
