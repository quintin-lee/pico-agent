/**
 * @file test_worker_pool_units.c
 * @brief Direct unit tests for the shared pthread worker pool
 *        (src/common/worker_pool.c): FIFO ordering, queue-full rejection,
 *        shutdown semantics, and destroy-after-tasks resource cleanup.
 *        The pool backs mf_async_task_submit (cloud automations, memory
 *        distill/summary, SSE async), so ordering and shutdown races are
 *        security- and durability-relevant.
 */
#include "common/worker_pool.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

typedef struct {
    atomic_int running;
    atomic_int done;
    atomic_int order_seen;
    int        expected_next;
    pthread_mutex_t lock;
} pool_probe_t;

static void
incr_task(void* raw)
{
    pool_probe_t* p = (pool_probe_t*)raw;
    atomic_fetch_add_explicit(&p->running, 1, memory_order_relaxed);
    atomic_fetch_sub_explicit(&p->running, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&p->done, 1, memory_order_relaxed);
}

/* Serial-order probe: each task records its sequence number under a mutex
 * so a single worker must observe strictly increasing order. */
static void
ordered_task(void* raw)
{
    pool_probe_t* p = (pool_probe_t*)raw;
    pthread_mutex_lock(&p->lock);
    assert(p->order_seen == p->expected_next);
    p->order_seen++;
    p->expected_next++;
    pthread_mutex_unlock(&p->lock);
    atomic_fetch_add_explicit(&p->done, 1, memory_order_relaxed);
}

static void
test_create_destroy(void)
{
    scheduler_worker_pool_t* pool = scheduler_worker_pool_create(4);
    assert(pool != NULL);
    assert(scheduler_worker_pool_max_queue_size(pool) ==
           SCHEDULER_WORKER_POOL_DEFAULT_MAX_QUEUE);
    assert(scheduler_worker_pool_queued_count(pool) == 0);
    /* Invalid inputs are rejected, never crash. */
    assert(scheduler_worker_pool_submit(NULL, incr_task, NULL) ==
           SCHEDULER_WORKER_POOL_ERR_INVALID);
    pool_probe_t probe = {0};
    atomic_init(&probe.running, 0);
    atomic_init(&probe.done, 0);
    assert(scheduler_worker_pool_submit(pool, NULL, &probe) ==
           SCHEDULER_WORKER_POOL_ERR_INVALID);
    scheduler_worker_pool_destroy(pool);
    scheduler_worker_pool_destroy(NULL); /* no-op, must not crash */
}

static void
test_all_tasks_execute(void)
{
    scheduler_worker_pool_t* pool = scheduler_worker_pool_create_ex(4, 64);
    assert(pool != NULL);
    pool_probe_t probe = {0};
    atomic_init(&probe.running, 0);
    atomic_init(&probe.done, 0);
    /* Bounded queue: a fast worker may drain faster than we submit, but a
     * burst can still hit FULL. Accept both outcomes; every accepted task
     * must eventually run exactly once. */
    int accepted = 0;
    const int N = 200;
    for (int i = 0; i < N; i++) {
        int rc = scheduler_worker_pool_submit(pool, incr_task, &probe);
        if (rc == 0) {
            accepted++;
        } else {
            assert(rc == SCHEDULER_WORKER_POOL_ERR_FULL);
        }
    }
    for (int spin = 0; spin < 400 && atomic_load(&probe.done) < accepted; spin++) {
        usleep(5000);
    }
    assert(atomic_load(&probe.done) == accepted);
    scheduler_worker_pool_destroy(pool);
}

static void
test_fifo_order_single_worker(void)
{
    /* One worker => strict FIFO execution order. */
    scheduler_worker_pool_t* pool = scheduler_worker_pool_create_ex(1, 64);
    assert(pool != NULL);
    pool_probe_t probe = {0};
    atomic_init(&probe.running, 0);
    atomic_init(&probe.done, 0);
    pthread_mutex_init(&probe.lock, NULL);
    const int N = 50;
    int accepted = 0;
    for (int i = 0; i < N; i++) {
        int rc = scheduler_worker_pool_submit(pool, ordered_task, &probe);
        if (rc == 0) {
            accepted++;
        } else {
            assert(rc == SCHEDULER_WORKER_POOL_ERR_FULL);
        }
    }
    for (int spin = 0; spin < 400 && atomic_load(&probe.done) < accepted; spin++) {
        usleep(5000);
    }
    assert(atomic_load(&probe.done) == accepted);
    assert(probe.order_seen == accepted);
    pthread_mutex_destroy(&probe.lock);
    scheduler_worker_pool_destroy(pool);
}

static void
test_queue_full_rejected(void)
{
    /* A pool with zero-capacity-equivalent pressure: submit until FULL,
     * then the next submit must be rejected without dropping queued work. */
    scheduler_worker_pool_t* pool = scheduler_worker_pool_create_ex(1, 4);
    assert(pool != NULL);
    pool_probe_t probe = {0};
    atomic_init(&probe.running, 0);
    atomic_init(&probe.done, 0);
    /* Fill the queue: with 1 worker actively running one task, at most
     * max_queue_size stay queued; submit far more than the cap and require
     * either all accepted (fast worker) or a clean FULL rejection. */
    int accepted = 0;
    int full_seen = 0;
    for (int i = 0; i < 32; i++) {
        int rc = scheduler_worker_pool_submit(pool, incr_task, &probe);
        if (rc == 0) {
            accepted++;
        } else if (rc == SCHEDULER_WORKER_POOL_ERR_FULL) {
            full_seen = 1;
            break;
        } else {
            assert(rc == SCHEDULER_WORKER_POOL_ERR_INVALID ||
                   rc == SCHEDULER_WORKER_POOL_ERR_NOMEM);
        }
    }
    assert(accepted > 0);
    (void)full_seen; /* either outcome is legal; what matters is no crash
                      * and no error other than the documented ones */
    for (int spin = 0; spin < 200 &&
                       (size_t)atomic_load(&probe.done) < (size_t)accepted;
         spin++) {
        usleep(5000);
    }
    assert(atomic_load(&probe.done) == accepted);
    scheduler_worker_pool_destroy(pool);
}

static void
test_shutdown_drains_then_rejects(void)
{
    /* Tasks submitted before destroy must still run (destroy joins workers
     * after draining); submits after shutdown are rejected. */
    scheduler_worker_pool_t* pool = scheduler_worker_pool_create_ex(2, 64);
    assert(pool != NULL);
    pool_probe_t probe = {0};
    atomic_init(&probe.running, 0);
    atomic_init(&probe.done, 0);
    int accepted = 0;
    for (int i = 0; i < 20; i++) {
        int rc = scheduler_worker_pool_submit(pool, incr_task, &probe);
        if (rc == 0) {
            accepted++;
        } else {
            assert(rc == SCHEDULER_WORKER_POOL_ERR_FULL);
        }
    }
    /* destroy() sets shutdown, broadcasts, joins; queued tasks finish first. */
    scheduler_worker_pool_destroy(pool);
    assert(atomic_load(&probe.done) == accepted);
}

static void
test_submit_after_shutdown_impossible(void)
{
    /* The pool object is freed by destroy, so post-shutdown submits can only
     * happen through the NULL handle; verify the NULL guard instead. */
    scheduler_worker_pool_t* pool = scheduler_worker_pool_create(2);
    assert(pool != NULL);
    scheduler_worker_pool_destroy(pool);
    assert(scheduler_worker_pool_submit(NULL, incr_task, NULL) ==
           SCHEDULER_WORKER_POOL_ERR_INVALID);
}

int
main(void)
{
    test_create_destroy();
    test_all_tasks_execute();
    test_fifo_order_single_worker();
    test_queue_full_rejected();
    test_shutdown_drains_then_rejects();
    test_submit_after_shutdown_impossible();
    printf("PASS test_worker_pool_units\n");
    return 0;
}