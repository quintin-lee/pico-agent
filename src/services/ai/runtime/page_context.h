#pragma once

#include "csilk/csilk.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 解析并净化前端传入的 page_context，格式化为受控运行时系统提示段
 *
 * 严格执行字段白名单与防提示词注入清洗：不信任客户端数值或自然语言指令，
 * 仅输出已验证的定位锚点（账本元数据、页面标识、实体 ID、时间窗及合法过滤条件）。
 *
 * @param raw_ctx         请求体中的 page_context JSON 对象（可为 NULL）
 * @param ledger_id       服务端已鉴权的当前账本 ID（<= 0 表示未指定）
 * @param ledger_name     服务端查询到的账本名称（可为 NULL）
 * @param ledger_currency 服务端查询到的账本基础币种（可为 NULL）
 * @param out_buf         输出缓冲区
 * @param out_cap         输出缓冲区容量
 * @return 实际写入字节数；无有效上下文或参数非法时返回 0 并清空 out_buf
 */
size_t ai_page_context_parse_and_format(const csilk_json_t* raw_ctx,
                                        int64_t             ledger_id,
                                        const char*         ledger_name,
                                        const char*         ledger_currency,
                                        char*               out_buf,
                                        size_t              out_cap);

#ifdef __cplusplus
}
#endif
