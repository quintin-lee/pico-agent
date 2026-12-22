#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AI_VISION_STRUCTURED_MAX_IMAGES          5
#define AI_VISION_STRUCTURED_MAX_TOTAL_B64_BYTES (25U * 1024U * 1024U)

/**
 * @brief 结构化多模态视觉调用请求参数（不附加自由对话提示词与脱敏近似指令）
 */
typedef struct {
    const char* const* image_urls;        /**< 1..5 张 data:image/<mime>;base64,... URL */
    size_t             image_count;       /**< 图片数量 */
    const char*        prompt;            /**< 完整结构化抽取提示词 */
    const char*        model_override;    /**< 可选模型覆盖 */
    const char*        provider_override; /**< 可选服务商覆盖 */
    int                max_tokens;        /**< <=0 时默认 4096 */
    double             temperature;       /**< <0 时默认 0.1 */
    int                timeout_sec;       /**< <=0 时默认 90 */
} ai_vision_structured_req_t;

/**
 * @brief 仅用于离线测试的视觉调用 Hook（传入已校验过的请求参数）
 */
typedef int (*ai_vision_structured_hook_fn)(const ai_vision_structured_req_t* req,
                                            char**                            out_raw_text,
                                            char*                             err_buf,
                                            size_t                            err_cap);

/**
 * @brief 注册/清除结构化视觉调用测试 Hook（NULL 恢复正常网络调用）
 */
void ai_vision_structured_set_test_hook(ai_vision_structured_hook_fn fn);

/**
 * @brief 执行结构化视觉抽取请求，输出模型原始响应文本
 *
 * @param req          请求参数（图片 data URL 与提示词）
 * @param out_raw_text 输出堆分配字符串（调用方负责 free），失败时置 NULL
 * @param err_buf      错误消息缓冲区
 * @param err_cap      错误消息缓冲区容量
 * @return 0 成功，-1 失败
 */
int ai_vision_call_structured(const ai_vision_structured_req_t* req,
                              char**                            out_raw_text,
                              char*                             err_buf,
                              size_t                            err_cap);

/**
 * @brief 从视觉模型原始文本中剥离 Markdown 代码围栏，提取 JSON 对象字符串
 *
 * @param raw 原始输出文本
 * @return 堆分配 JSON 子串（调用方负责 free），输入为空时返回 NULL
 */
char* ai_vision_extract_json_block(const char* raw);

#ifdef __cplusplus
}
#endif
