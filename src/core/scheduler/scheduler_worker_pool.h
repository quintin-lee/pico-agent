#pragma once

#include <stdbool.h>
#include <stddef.h>

/**
 * @file scheduler_worker_pool.h
 * @brief 调度器工作线程池接口
 *
 * 线程池用于异步执行定时任务（如 AI 任务、行情刷新），避免阻塞调度主循环。
 * 任务以 FIFO 队列形式排队，由固定数量的工作线程竞争取出执行。
 */

#ifdef __cplusplus
extern "C" {
#endif

/** 默认队列上限（与 worker 线程池容量保护一致） */
#define SCHEDULER_WORKER_POOL_DEFAULT_MAX_QUEUE 1024U

/** submit 错误码 */
#define SCHEDULER_WORKER_POOL_ERR_INVALID  (-1)
#define SCHEDULER_WORKER_POOL_ERR_SHUTDOWN (-2)
#define SCHEDULER_WORKER_POOL_ERR_FULL     (-3)
#define SCHEDULER_WORKER_POOL_ERR_NOMEM    (-4)

/** 任务函数签名：arg 为提交时传入的不透明上下文指针 */
typedef void (*scheduler_task_func_t)(void* arg);

/** 线程池不透明句柄（具体结构定义在 .c 文件中） */
typedef struct scheduler_worker_pool scheduler_worker_pool_t;

/**
 * @brief 创建线程池并启动工作线程（使用默认队列上限 1024）
 *
 * @param num_threads 工作线程数量（<=0 时按默认 3 个处理）
 * @return 线程池句柄；创建或启动失败返回 NULL
 */
scheduler_worker_pool_t* scheduler_worker_pool_create(int num_threads);

/**
 * @brief 创建线程池并显式指定待处理队列上限
 *
 * @param num_threads    工作线程数量（<=0 时按默认 3 个处理）
 * @param max_queue_size 队列长度上限（0 时按默认 1024 处理）
 * @return 线程池句柄；创建或启动失败返回 NULL
 */
scheduler_worker_pool_t* scheduler_worker_pool_create_ex(int num_threads, size_t max_queue_size);

/**
 * @brief 获取当前已排队等待执行的任务数量（线程安全）
 */
size_t scheduler_worker_pool_queued_count(scheduler_worker_pool_t* pool);

/**
 * @brief 获取线程池配置的队列长度上限（线程安全）
 */
size_t scheduler_worker_pool_max_queue_size(scheduler_worker_pool_t* pool);

/**
 * @brief 向线程池提交一个异步任务（FIFO 顺序）
 *
 * @param pool 线程池句柄
 * @param func 任务函数
 * @param arg  传给任务函数的不透明参数（生命周期由调用方管理）
 * @return 0 成功入队；<0 参数非法、线程池已关闭、队列已满或内存分配失败
 */
int
scheduler_worker_pool_submit(scheduler_worker_pool_t* pool, scheduler_task_func_t func, void* arg);

/**
 * @brief 关闭并销毁线程池
 *
 * 设置 shutdown 标志并广播唤醒所有工作线程，等待其处理完已取出的任务后退出，
 * 最后释放队列中尚未执行的任务节点与所有资源。调用后句柄失效。
 *
 * @param pool 线程池句柄（可传 NULL，无操作）
 */
void scheduler_worker_pool_destroy(scheduler_worker_pool_t* pool);

#ifdef __cplusplus
}
#endif
