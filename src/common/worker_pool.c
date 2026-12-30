#include "common/worker_pool.h"

#include <pthread.h>
#include <stdlib.h>

/**
 * @file worker_pool.c
 * @brief Fixed-size pthread-based worker thread pool implementation
 *
 * The queue uses a singly linked list + mutex + condition variable: the producer locks, enqueues and signals on submit,
 * workers sleep in cond_wait while the queue is empty and not shut down; dequeued tasks run outside the lock to avoid
 * blocking other threads from taking tasks. destroy broadcasts a wakeup and joins all threads.
 */

/** Queue node: stores the task function and an opaque argument */
typedef struct scheduler_task_node {
    scheduler_task_func_t       func; /**< task function */
    void*                       arg;  /**< task argument */
    struct scheduler_task_node* next; /**< next node */
} scheduler_task_node_t;

/** Thread pool internal structure (opaque to callers) */
struct scheduler_worker_pool {
    pthread_t*             threads;        /**< worker thread ID array */
    bool*                  started;        /**< whether each thread started successfully */
    int                    num_threads;    /**< thread count */
    scheduler_task_node_t* head;           /**< queue head */
    scheduler_task_node_t* tail;           /**< queue tail */
    size_t                 queued;         /**< number of pending tasks currently in the queue */
    size_t                 max_queue_size; /**< queue length limit */
    pthread_mutex_t        lock;           /**< protects the queue and shutdown flag */
    pthread_cond_t         cond;           /**< queue non-empty / shutdown notification */
    bool                   shutdown;       /**< whether shutdown has been requested */
};

/**
 * @brief Worker thread main loop
 *
 * Locks and waits for a task; cond_wait if the queue is empty and not shut down; exits if shut down and empty.
 * Unlocks immediately after dequeuing, runs the task function and frees the node outside the lock for better concurrency.
 *
 * @param arg pointer to the owning thread pool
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

        /* Shut down with no pending tasks: exit thread */
        if (pool->shutdown && !pool->head) {
            pthread_mutex_unlock(&pool->lock);
            break;
        }

        /* Dequeue a node from the head */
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

        /* Run the task outside the lock to avoid blocking other threads from taking tasks */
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
 * @brief Create a thread pool and start worker threads
 *
 * Falls back to 3 when num_threads <= 0. Zero-initializes with calloc and calls pthread_create one by one;
 * if no thread starts successfully, cleans up resources and returns NULL.
 *
 * @param num_threads number of worker threads
 * @return thread pool handle, or NULL on failure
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
 * @brief Submit a task to the queue (FIFO) and wake one worker thread
 *
 * Checks shutdown and appends a node under the lock; returns -1 immediately if node allocation fails or the pool is shut down.
 * The caller guarantees arg's lifetime - the pool only stores the pointer and does not free it.
 *
 * @param pool thread pool handle
 * @param func task function
 * @param arg  task argument
 * @return 0 on success; <0 invalid parameters / shut down / out of memory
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
 * @brief Shut down the thread pool and release all resources
 *
 * Drains, does NOT discard: workers exit only when the queue is empty
 * (shutdown && !head), so destroy blocks until every submitted task has run
 * and every started thread has been joined. The residual-node sweep below is
 * a defensive fallback (normally a no-op). If a caller needs fast shutdown
 * without waiting for the backlog, it must drain the queue itself first.
 *
 * @param pool thread pool handle (no-op when NULL)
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

    /* Free residual unexecuted task nodes in the queue */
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
