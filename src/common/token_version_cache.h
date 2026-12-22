#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file token_version_cache.h
 * @brief JWT token_version 查询的进程内短期缓存（线程安全）
 *
 * csilk 是单进程 worker 线程模型，该缓存即为**进程内广播失效**载体：
 * 任何线程调用 tv_cache_invalidate() 后，所有 worker 的后续鉴权都会立即
 * 回源查库。TTL 只约束"外部直接改库"（另一实例 / CLI / 手工 SQL）的滞后窗口。
 */

/** 缓存命中条件：未过期 且 found 且版本相同。调用方需传入 CLOCK_MONOTONIC 毫秒值。 */
bool tv_cache_try_get(int64_t user_id, int expected_version, int64_t now_ms);

/** 写入/覆盖一个用户条目；expire = now_ms + TV_CACHE_TTL_MS。 */
void tv_cache_put(int64_t user_id, int db_version, bool found, int64_t now_ms);

/** 进程内广播失效：清除指定用户的所有缓存条目。 */
void tv_cache_invalidate(int64_t user_id);

/** 仅供单元测试使用：清空整个缓存。 */
void tv_cache_reset(void);

#ifdef __cplusplus
}
#endif
