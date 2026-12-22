#include "core/scheduler/scheduler_worker_pool.h"

#include <pthread.h>
#include <stdlib.h>

/**
 * @file scheduler_worker_pool.c
 * @brief 基于 pthread 的固定大小工作线程池实现
 *
 * 队列用单向链表 + 互斥锁 + 条件变量实现：生产者 submit 时加锁入队并 signal，
 * 工作线程在队列为空且未关闭时 cond_wait 休眠；取出的任务在锁外执行，
 * 避免执行期间阻塞其他线程取任务。destroy 时广播唤醒并 join 所有线程。
 */

/** 队列节点：保存任务函数与不透明参数 */
typedef struct scheduler_task_node {
    scheduler_task_func_t       func; /**< 任务函数 */
    void*                       arg;  /**< 任务参数 */
    struct scheduler_task_node* next; /**< 下一个节点 */
} scheduler_task_node_t;

/** 线程池内部结构（对外不透明） */
struct scheduler_worker_pool {
    pthread_t*             threads;        /**< 工作线程 ID 数组 */
    bool*                  started;        /**< 各线程是否成功启动 */
    int                    num_threads;    /**< 线程数量 */
    scheduler_task_node_t* head;           /**< 队列头 */
    scheduler_task_node_t* tail;           /**< 队列尾 */
    size_t                 queued;         /**< 当前队列中的待执行任务数 */
    size_t                 max_queue_size; /**< 队列长度上限 */
    pthread_mutex_t        lock;           /**< 保护队列与 shutdown 标志 */
    pthread_cond_t         cond;           /**< 队列非空/关闭通知 */
    bool                   shutdown;       /**< 是否已请求关闭 */
};

/**
 * @brief 工作线程主循环
 *
 * 加锁等待任务；若队列空且未关闭则 cond_wait；若已关闭且队列空则退出。
 * 取出节点后立刻解锁，在锁外执行任务函数并释放节点，提高并发度。
 *
 * @param arg 指向所属线程池的指针
 * @return NULL
 */
static void*
worker_thread(void* arg)
{
    scheduler_worker_pool_t* pool = (scheduler_worker_pool_t*)arg;

    while (1) {
        pthread_mutex_lock(&pool->lock);
        while (!pool->head && !pool->shutdown) {
            pthread_cond_wait(&pool->cond, &pool->lock);
        }

        /* 已关闭且没有待处理任务：退出线程 */
        if (pool->shutdown && !pool->head) {
            pthread_mutex_unlock(&pool->lock);
            break;
        }

        /* 从队头摘取节点 */
        scheduler_task_node_t* node = pool->head;
        if (node) {
            pool->head = node->next;
            if (!pool->head) {
                pool->tail = NULL;
            }
            if (pool->queued > 0) {
                pool->queued--;
            }
        }
        pthread_mutex_unlock(&pool->lock);

        /* 在锁外执行任务，避免阻塞其他线程取任务 */
        if (node) {
            if (node->func) {
                node->func(node->arg);
            }
            free(node);
        }
    }

    return NULL;
}

/**
 * @brief 创建线程池并启动工作线程
 *
 * num_threads <= 0 时回退为 3。用 calloc 零初始化，逐个 pthread_create；
 * 若一个线程都没启动成功，则清理资源并返回 NULL。
 *
 * @param num_threads 工作线程数量
 * @return 线程池句柄；失败返回 NULL
 */
scheduler_worker_pool_t*
scheduler_worker_pool_create_ex(int num_threads, size_t max_queue_size)
{
    if (num_threads <= 0) {
        num_threads = 3;
    }
    if (max_queue_size == 0) {
        max_queue_size = SCHEDULER_WORKER_POOL_DEFAULT_MAX_QUEUE;
    }

    scheduler_worker_pool_t* pool =
        (scheduler_worker_pool_t*)calloc(1, sizeof(scheduler_worker_pool_t));
    if (!pool) {
        return NULL;
    }

    pool->num_threads = num_threads;
    pool->max_queue_size = max_queue_size;
    pool->threads = (pthread_t*)calloc((size_t)num_threads, sizeof(pthread_t));
    pool->started = (bool*)calloc((size_t)num_threads, sizeof(bool));
    if (!pool->threads || !pool->started) {
        free(pool->threads);
        free(pool->started);
        free(pool);
        return NULL;
    }

    pthread_mutex_init(&pool->lock, NULL);
    pthread_cond_init(&pool->cond, NULL);

    int started_count = 0;
    for (int i = 0; i < num_threads; i++) {
        if (pthread_create(&pool->threads[i], NULL, worker_thread, pool) == 0) {
            pool->started[i] = true;
            started_count++;
        }
    }
    if (started_count == 0) {
        scheduler_worker_pool_destroy(pool);
        return NULL;
    }

    return pool;
}

scheduler_worker_pool_t*
scheduler_worker_pool_create(int num_threads)
{
    return scheduler_worker_pool_create_ex(num_threads, SCHEDULER_WORKER_POOL_DEFAULT_MAX_QUEUE);
}

size_t
scheduler_worker_pool_queued_count(scheduler_worker_pool_t* pool)
{
    if (!pool) {
        return 0;
    }
    pthread_mutex_lock(&pool->lock);
    size_t q = pool->queued;
    pthread_mutex_unlock(&pool->lock);
    return q;
}

size_t
scheduler_worker_pool_max_queue_size(scheduler_worker_pool_t* pool)
{
    if (!pool) {
        return 0;
    }
    pthread_mutex_lock(&pool->lock);
    size_t m = pool->max_queue_size;
    pthread_mutex_unlock(&pool->lock);
    return m;
}

/**
 * @brief 提交任务入队（FIFO），唤醒一个工作线程
 *
 * 在锁内检查 shutdown 并追加节点；构造节点时分配失败或线程池已关闭则直接返回 -1。
 * arg 的生命周期由调用方保证——线程池只保存指针，不负责释放。
 *
 * @param pool 线程池句柄
 * @param func 任务函数
 * @param arg  任务参数
 * @return 0 成功；<0 参数非法/已关闭/内存不足
 */
int
scheduler_worker_pool_submit(scheduler_worker_pool_t* pool, scheduler_task_func_t func, void* arg)
{
    if (!pool || !func) {
        return SCHEDULER_WORKER_POOL_ERR_INVALID;
    }

    scheduler_task_node_t* node = (scheduler_task_node_t*)malloc(sizeof(scheduler_task_node_t));
    if (!node) {
        return SCHEDULER_WORKER_POOL_ERR_NOMEM;
    }
    node->func = func;
    node->arg = arg;
    node->next = NULL;

    pthread_mutex_lock(&pool->lock);
    if (pool->shutdown) {
        pthread_mutex_unlock(&pool->lock);
        free(node);
        return SCHEDULER_WORKER_POOL_ERR_SHUTDOWN;
    }
    if (pool->queued >= pool->max_queue_size) {
        pthread_mutex_unlock(&pool->lock);
        free(node);
        return SCHEDULER_WORKER_POOL_ERR_FULL;
    }

    if (!pool->head) {
        pool->head = node;
        pool->tail = node;
    } else {
        pool->tail->next = node;
        pool->tail = node;
    }
    pool->queued++;

    pthread_cond_signal(&pool->cond);
    pthread_mutex_unlock(&pool->lock);
    return 0;
}

/**
 * @brief 关闭线程池并释放全部资源
 *
 * 设置 shutdown=true 并广播唤醒所有等待线程，使它们在队列耗尽后退出；
 * join 所有成功启动的线程，再释放队列中尚未执行的任务节点、
 * 互斥量/条件变量及线程池本身。工作线程已取出的任务会在退出前执行完毕。
 *
 * @param pool 线程池句柄（NULL 时无操作）
 */
void
scheduler_worker_pool_destroy(scheduler_worker_pool_t* pool)
{
    if (!pool) {
        return;
    }

    pthread_mutex_lock(&pool->lock);
    pool->shutdown = true;
    pthread_cond_broadcast(&pool->cond);
    pthread_mutex_unlock(&pool->lock);

    for (int i = 0; i < pool->num_threads; i++) {
        if (pool->started && pool->started[i]) {
            pthread_join(pool->threads[i], NULL);
        }
    }

    /* 释放队列中残留的未执行任务节点 */
    scheduler_task_node_t* cur = pool->head;
    while (cur) {
        scheduler_task_node_t* next = cur->next;
        free(cur);
        cur = next;
    }
    pool->head = NULL;
    pool->tail = NULL;
    pool->queued = 0;

    pthread_mutex_destroy(&pool->lock);
    pthread_cond_destroy(&pool->cond);
    free(pool->started);
    free(pool->threads);
    free(pool);
}
