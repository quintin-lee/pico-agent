#pragma once
#include "csilk/csilk.h"
#include "csilk/drivers/ai.h"
#include "services/ai/policy/permission.h"
#include "services/ai/policy/risk.h"
#include "services/ai/tools/context.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ai_tool_s ai_tool_t;

/**
 * @brief 自定义参数业务逻辑校验函数指针
 */
typedef int (*ai_tool_validate_fn)(const ai_tool_t*    tool,
                                   const csilk_json_t* args,
                                   char*               err_buf,
                                   size_t              err_sz);

/**
 * @brief 工具实际执行逻辑函数指针
 * @return 堆分配的 JSON 字符串结果（调用方负责释放）
 */
typedef char* (*ai_tool_execute_fn)(const ai_tool_t*         tool,
                                    const ai_tool_context_t* ctx,
                                    const csilk_json_t*      args);

/**
 * @struct ai_tool_s
 * @brief 统一 AI 工具模型定义
 */
#define AI_TOOL_MAX_TOOLS 128

struct ai_tool_s {
    const char*           name;              /**< 工具唯一标识名（如 "get_assets"） */
    const char*           description;       /**< 工具功能描述 */
    const char*           action_type;       /**< 可选：confirm_* 工具绑定的 action_type */
    csilk_json_t*         parameters_schema; /**< 参数 JSON Schema */
    ai_permission_level_t permission;        /**< 权限要求等级 */
    ai_risk_level_t       risk;              /**< 风险等级 */
    bool                  is_mutation;       /**< 是否为金融写操作/动账 */
    bool                  is_coding_tool;    /**< 是否为本地/Runner Coding 工具（默认不对远程 HTTP 对话暴露） */
    bool                  parallel_safe;     /**< 是否允许在批次中并行执行 */
    bool
        ratio_only_allowed; /**< 是否允许在 ratio_only 隐私模式下执行（默认 false；仅无金额/持仓副作用工具显式放行） */
    bool requires_id; /**< 是否必须携带关联资源 ID（资产/分类/账户），防模型凭空捏造 */
    bool
        internal_only; /**< 仅供后端/卡片确认调用，不对 LLM 开放 Function Calling 定义（防御 HITL 绕过） */
    ai_tool_validate_fn validate; /**< 业务规则校验函数（可选） */
    ai_tool_execute_fn  execute;  /**< 执行逻辑函数 */
};

/**
 * @brief 初始化工具注册表并自动注册所有系统内置工具
 */
void ai_tool_registry_init(void);

/**
 * @brief 查询工具是否要求必须携带关联资源 ID（资产/分类/账户）
 *
 * 内置写路径工具（propose/confirm）标记为 true。防伪造用途：来自模型文本的
 * action 卡片可以写任意 id；要求携带注册表标记为 true 的工具签发的
 * draft_token + 原始 id，使伪造卡片无法落账。
 *
 * @param name 工具全名（MCP 工具返回 false）
 * @return true 要求关联 ID
 */
bool ai_tool_requires_id(const char* name);

/**
 * @brief 注册工具
 */
int ai_tool_register(const ai_tool_t* tool);

/**
 * @brief 根据名称注销工具
 */
int ai_tool_unregister(const char* name);

/**
 * @brief 根据名称查找工具
 */
const ai_tool_t* ai_tool_find(const char* name);

/**
 * @brief 根据 action_type 查找对应的 internal_only 确认工具名称
 */
const char* ai_tool_find_confirm_tool_by_action(const char* action_type);

/**
 * @brief 获取所有已注册工具列表
 */
const ai_tool_t** ai_tool_list_all(size_t* count);

/**
 * @brief 获取用于 OpenAI Function Calling 的 csilk_ai_tool_t 数组定义
 */
const csilk_ai_tool_t* ai_tool_get_csilk_definitions(size_t* count);

/**
 * @brief 获取仅非动账（只读）工具的 csilk_ai_tool_t 数组定义。
 *        供 IM 机器人等只读入口使用: 过滤掉 is_mutation 与 internal_only 工具,
 *        使 LLM 只能调用查询类工具 (持仓/汇率/交易历史等), 无法发起写操作。
 */
const csilk_ai_tool_t* ai_tool_get_readonly_csilk_definitions(size_t* count);

/**
 * @brief 获取内置 Coding 工具的 csilk_ai_tool_t 数组定义。
 *        仅在本地 CLI/exec/app-server 或绑定了在线 Runner 的云端对话中注入。
 */
const csilk_ai_tool_t* ai_tool_get_coding_csilk_definitions(size_t* count);

/**
 * @brief 将基础工具集与内置 Coding 工具集合并（返回堆分配数组，调用方 free）。
 */
csilk_ai_tool_t* ai_tool_merge_with_coding_definitions(const csilk_ai_tool_t* base,
                                                       size_t                 base_count,
                                                       size_t*                out_count);

/**
 * @brief 按工具名取 csilk_ai_tool_t 定义子集（用于受控能力档白名单）。
 *        自动跳过 internal_only 工具；未在注册表中出现的名字忽略。
 * @param names    工具名数组（按 count 个读取）
 * @param count    名字个数
 * @param out      调用方提供的输出缓冲区
 * @param out_cap  输出缓冲区容量
 * @return 实际写入 out 的工具定义个数
 */
size_t ai_tool_get_csilk_definitions_subset(const char* const* names,
                                            size_t             count,
                                            csilk_ai_tool_t*   out,
                                            size_t             out_cap);

#ifdef __cplusplus
}
#endif
