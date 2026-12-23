#pragma once
#include "common/ai_config.h"
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 根据 provider id 查询对应的服务商配置
 */
const ai_provider_t* ai_model_find_provider(const ai_config_t* cfg, const char* provider_id);

/**
 * @brief 规范化并校验显式 AI 驱动名称 ("openai" / "anthropic" / "ollama" / "auto")
 * @return 规范化后的静态字符串指针；"auto" 表示清空旧值、按 provider id / base_url
 *         重新推断；NULL/空串或未知值则返回 NULL
 */
const char* ai_provider_normalize_driver(const char* driver);

/**
 * @brief 根据 provider_id 与 base_url 解析底层 csilk AI 驱动名称 ("ollama" / "anthropic" / "openai")
 */
const char* ai_model_resolve_driver(const char* provider_id, const char* base_url);

/**
 * @brief 优先使用显式驱动声明（"auto" 等效缺失），否则回退至 provider_id/base_url 推断
 */
const char* ai_model_resolve_driver_ex(const char* explicit_driver,
                                       const char* provider_id,
                                       const char* base_url);

/**
 * @brief 解析 ai_provider_t 的底层 csilk AI 驱动名称（优先 prov->driver，未设置时回退推断）
 */
const char* ai_provider_resolve_driver(const ai_provider_t* provider);

/**
 * @brief 构建指定服务商的聊天补全端点 URL
 */
int ai_model_build_chat_url(const ai_provider_t* provider, char* out_url, size_t sz);

/**
 * @brief 测试指定服务商与模型的连通性
 */
int
ai_model_test_provider(const ai_provider_t* provider, const char* model, char* out_msg, size_t sz);

/**
 * @brief 解析服务商有效 API Key（优先 provider->api_key，支持 ${ENV_VAR} 环境变量引用，
 *        空值或占位符时回退 config_secret_get("AI_API_KEY")）
 * @return 0 成功读取到非空密钥，-1 未配置（调用方使用完须 explicit_bzero 清零 out_buf）
 */
int ai_provider_resolve_api_key(const ai_provider_t* provider, char* out_buf, size_t out_sz);

/**
 * @brief 设置当前进程作为本地运行时（cli/exec/app-server/mcp-server）时的默认 allow_local 策略
 *
 * 远端 serve 模式不得调用（保持默认 false）。显式环境变量 PICO_AGENT_AI_ALLOW_LOCAL 优先级高于该默认值。
 */
void ai_provider_set_local_runtime_default(bool allow_local);

/**
 * @brief 判断当前 AI 驱动是否允许访问回环/内网地址
 *
 * 优先级：
 *   1. ollama 驱动始终允许；
 *   2. 显式环境变量 PICO_AGENT_AI_ALLOW_LOCAL（"1" 或不区分大小写 "true" -> true，其他非空值如 "0" -> false）；
 *   3. 由 ai_provider_set_local_runtime_default() 设置的本地运行时默认值（默认 false）。
 */
bool ai_provider_allow_local(const char* driver_name);

/**
 * @brief 判断供应商是否为解析驱动为 ollama 且端点属于本地/内网的模型实例
 */
bool ai_provider_is_local_ollama(const ai_provider_t* provider);

#ifdef __cplusplus
}
#endif
