#pragma once

#include <stdbool.h>
#include <stddef.h>

/**
 * @file worker_pool.h
 * @brief Generic worker thread pool interface
 *
 * The pool asynchronously executes background tasks (such as async AI tasks and SSE stream processing)
 * to avoid blocking the main event loop. Tasks are queued FIFO and executed by a fixed number of competing workers.
 */

#ifdef __cplusplus
extern "C" {
#endif

/** Default queue limit (consistent with worker pool capacity protection) */
#define SCHEDULER_WORKER_POOL_DEFAULT_MAX_QUEUE 1024U

/** submit error codes */
#define SCHEDULER_WORKER_POOL_ERR_INVALID  (-1)
#define SCHEDULER_WORKER_POOL_ERR_SHUTDOWN (-2)
#define SCHEDULER_WORKER_POOL_ERR_FULL     (-3)
#define SCHEDULER_WORKER_POOL_ERR_NOMEM    (-4)

/** Task function signature: arg is the opaque context pointer passed at submission */
typedef void (*scheduler_task_func_t)(void* arg);

/** Opaque thread pool handle (concrete struct defined in the .c file) */
typedef struct scheduler_worker_pool scheduler_worker_pool_t;

/**
 * @brief Create a thread pool and start worker threads (uses default queue limit 1024)
 *
 * @param num_threads number of worker threads (<=0 defaults to 3)
 * @return thread pool handle, or NULL on creation/startup failure
 */
scheduler_worker_pool_t* scheduler_worker_pool_create(int num_threads);

/**
 * @brief Create a thread pool with an explicit pending queue limit
 *
 * @param num_threads    number of worker threads (<=0 defaults to 3)
 * @param max_queue_size queue length limit (0 defaults to 1024)
 * @return thread pool handle, or NULL on creation/startup failure
 */
scheduler_worker_pool_t* scheduler_worker_pool_create_ex(int num_threads, size_t max_queue_size);

/**
 * @brief Get the number of tasks currently queued waiting to execute (thread-safe)
 */
size_t scheduler_worker_pool_queued_count(scheduler_worker_pool_t* pool);

/**
 * @brief Get the configured queue length limit of the pool (thread-safe)
 */
size_t scheduler_worker_pool_max_queue_size(scheduler_worker_pool_t* pool);

/**
 * @brief Submit an async task to the pool (FIFO order)
 *
 * @param pool thread pool handle
 * @param func task function
 * @param arg  opaque argument passed to the task function (lifetime managed by caller)
 * @return 0 enqueued; <0 invalid parameters, pool shut down, queue full or allocation failure
 */
int
scheduler_worker_pool_submit(scheduler_worker_pool_t* pool, scheduler_task_func_t func, void* arg);

/**
 * @brief Shut down and destroy the thread pool
 *
 * Sets the shutdown flag and broadcasts to wake all workers, waits for them to finish tasks already dequeued and exit,
 * then frees unexecuted task nodes in the queue and all resources. The handle is invalid after this call.
 *
 * @param pool thread pool handle (may be NULL, no-op)
 */
void scheduler_worker_pool_destroy(scheduler_worker_pool_t* pool);

#ifdef __cplusplus
}
#endif
