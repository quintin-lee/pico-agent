#pragma once

/**
 * @file sse_async.h
 * @brief AI SSE 流式响应工作线程池与 csilk 事件循环异步桥接层
 *
 * 将耗时 AI 多轮推理、工具执行与阻塞等待（如 Vision / MCP / 摘要）从 csilk I/O
 * 事件循环线程卸载到独立的工作线程池；工作线程通过 csilk_ctx_acquire_async()
 * 锁定连接生命周期，经由 csilk_dispatch() 将每条 SSE 帧与流结束动作序列化回到
 * 所属 worker 事件循环线程安全写出（含加密信封与背压控制）。
 */

#include "csilk/csilk.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 异步 SSE 工作函数签名（运行于工作线程池线程；c 仅用于绑定的 mf_sse_* 路由） */
typedef void (*mf_sse_async_fn_t)(csilk_ctx_t* c, void* arg);

/** 异步 SSE 作业参数清理函数（在工作线程收尾或提交失败时调用） */
typedef void (*mf_sse_async_cleanup_fn_t)(void* arg);

/**
 * @brief 初始化 AI SSE 异步工作线程池
 * @param num_threads 工作线程数（<=0 时读取 PICO_AGENT_AI_SSE_WORKERS，范围 2..32，默认 8）
 * @return 0 成功，-1 失败
 */
int mf_sse_async_pool_init(int num_threads);

/**
 * @brief 挂载 csilk_server STOP 生命周期钩子，确保事件循环停机前关断跨线程 dispatch 闸门
 */
void mf_sse_async_attach_server(csilk_server_t* server);

/**
 * @brief 通知所有在途 AI SSE 流立即进入协作取消状态（可在信号停机线程调用）
 */
void mf_sse_async_request_stop(void);

/**
 * @brief 停止闸门并等待 AI SSE 线程池内所有工作线程安全退出（必须在释放 app/db 前调用）
 */
void mf_sse_async_pool_shutdown(void);

/**
 * @brief 查询是否正在停机（工作循环可据此提前中止等待）
 */
bool mf_sse_async_is_stopping(void);

/**
 * @brief 查询 AI SSE 异步线程池是否已就绪
 */
bool mf_sse_async_is_available(void);

/**
 * @brief 将 SSE 处理器卸载到异步工作线程池执行
 *
 * 必须在所属 I/O 事件循环线程调用，且通常紧随 mf_sse_init(c) 之后。
 * - 若线程池未初始化（如独立单元测试直调 handler），返回 1（调用方应回退同步执行，不接管 arg 所有权）；
 * - 若服务正在停机，返回 -1（未接管 arg 所有权，调用方需自行 cleanup 并结束 SSE）；
 * - 若成功入队，接管 arg 所有权并由工作线程释放，返回 0。
 */
int mf_sse_async_submit(csilk_ctx_t*               c,
                        mf_sse_async_fn_t          fn,
                        void*                      arg,
                        mf_sse_async_cleanup_fn_t  cleanup);

/* ---- 供 common/sse.c 调用的线程局部透明桥接接口 ---- */

/** 判断当前调用线程是否已绑定指向 c 的异步 SSE 通道 */
bool mf_sse_async_is_bound(csilk_ctx_t* c);

/** 查询当前线程绑定的异步 SSE 通道是否已断开或停机（未绑定时返回 false） */
bool mf_sse_async_current_is_closed(void);

/** 从工作线程通过背压 + csilk_dispatch 发送一条 SSE 事件（NULL/NULL 为 keepalive） */
int mf_sse_async_send(csilk_ctx_t* c, const char* event, const char* data);

/** 从工作线程投递终端结束事件并在所属事件循环线程完成 csilk_response_end + 租约释放 */
void mf_sse_async_end(csilk_ctx_t* c);

#ifdef __cplusplus
}
#endif
