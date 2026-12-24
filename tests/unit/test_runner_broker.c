#include "services/ai/runner/runner_broker.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int64_t user_id;
    char    runner_id[64];
} poller_arg_t;

static void*
poller_thread(void* raw)
{
    poller_arg_t* a = (poller_arg_t*)raw;
    char*         job_json = NULL;
    int           rc = runner_broker_poll_job(a->user_id, a->runner_id, 5000, &job_json);
    assert(rc == 0 && job_json != NULL);
    csilk_json_t* job = csilk_json_parse(job_json);
    free(job_json);
    assert(job != NULL);
    const char* job_id = csilk_json_get_string(job, "job_id");
    const char* tool_name = csilk_json_get_string(job, "tool_name");
    assert(job_id && strcmp(tool_name, "read_file") == 0);
    int crc = runner_broker_complete_job(
        a->user_id, a->runner_id, job_id, "{\"ok\":true,\"content\":\"hello\"}", "chunk1", "a.c", "+line");
    assert(crc == 0);
    csilk_json_free(job);
    return NULL;
}

typedef struct {
    int64_t user_id;
    char    request_id[64];
} approver_arg_t;

static void*
approver_thread(void* raw)
{
    approver_arg_t* a = (approver_arg_t*)raw;
    usleep(50000);
    /* Wrong user must fail */
    assert(runner_approval_respond(a->user_id + 1, a->request_id, AI_APPROVAL_ALLOW_ONCE, "") != 0);
    assert(runner_approval_respond(a->user_id, a->request_id, AI_APPROVAL_ALLOW_SESSION, "ok") == 0);
    return NULL;
}

static bool g_got_chunk = false;
static bool g_got_diff = false;

static void
on_chunk_test(const char* call_id, const char* stream, const char* chunk, void* udata)
{
    (void)call_id;
    (void)stream;
    (void)udata;
    if (chunk && strcmp(chunk, "chunk1") == 0) {
        g_got_chunk = true;
    }
}

static void
on_diff_test(const char* call_id, const char* path, const char* diff, void* udata)
{
    (void)call_id;
    (void)udata;
    if (path && strcmp(path, "a.c") == 0 && diff && strcmp(diff, "+line") == 0) {
        g_got_diff = true;
    }
}

int
main(void)
{
    runner_broker_init();

    char rid[64] = {0};
    assert(runner_broker_register(
               101, "laptop", "dev", "linux", "/tmp/ws", "ctx", AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, rid, sizeof(rid)) == 0);
    assert(strncmp(rid, "rnr_", 4) == 0);

    /* Multi-tenant isolation */
    runner_info_t info;
    assert(runner_broker_get(101, rid, &info) == 0);
    assert(runner_broker_get(202, rid, &info) != 0);
    assert(runner_broker_unregister(202, rid) != 0);

    csilk_json_t* list_a = runner_broker_list_for_user(101);
    csilk_json_t* list_b = runner_broker_list_for_user(202);
    assert(csilk_json_array_size(list_a) == 1);
    assert(csilk_json_array_size(list_b) == 0);
    csilk_json_free(list_a);
    csilk_json_free(list_b);

    /* Job dispatch + long-poll + chunk/diff callbacks */
    poller_arg_t pa = {.user_id = 101};
    snprintf(pa.runner_id, sizeof(pa.runner_id), "%s", rid);
    pthread_t pt;
    assert(pthread_create(&pt, NULL, poller_thread, &pa) == 0);

    char* result = NULL;
    int   drc = runner_broker_dispatch_tool(101,
                                          rid,
                                          "call_1",
                                          "read_file",
                                          "{\"path\":\"a.c\"}",
                                          AI_SANDBOX_WORKSPACE_WRITE,
                                          NULL,
                                          5000,
                                          on_chunk_test,
                                          on_diff_test,
                                          NULL,
                                          &result);
    pthread_join(pt, NULL);
    assert(drc == 0 && result && strstr(result, "hello") != NULL);
    assert(g_got_chunk && g_got_diff);
    free(result);

    /* Approval hub wait + respond + tenant isolation */
    ai_approval_request_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.request_id, sizeof(req.request_id), "apr_test_1");
    approver_arg_t aa = {.user_id = 101};
    snprintf(aa.request_id, sizeof(aa.request_id), "%s", req.request_id);
    pthread_t at;
    assert(pthread_create(&at, NULL, approver_thread, &aa) == 0);

    ai_approval_decision_t dec = AI_APPROVAL_DENY;
    char                   fb[128] = {0};
    assert(runner_approval_wait(101, 1, &req, NULL, 5000, &dec, fb, sizeof(fb)) == 0);
    pthread_join(at, NULL);
    assert(dec == AI_APPROVAL_ALLOW_SESSION);
    assert(strcmp(fb, "ok") == 0);

    assert(runner_broker_unregister(101, rid) == 0);
    assert(runner_broker_get(101, rid, &info) != 0);

    /* Sandbox ceiling clamping & dispatch escalation denial */
    unsetenv("PICO_RUNNER_MAX_SANDBOX_MODE");
    char rid_clamp[64] = {0};
    assert(runner_broker_register(
               101, "clamp", "dev", "linux", "/tmp/ws", "ctx", AI_SANDBOX_DANGER_FULL_ACCESS, AI_APPROVAL_ON_REQUEST, rid_clamp, sizeof(rid_clamp)) == 0);
    assert(runner_broker_get(101, rid_clamp, &info) == 0);
    assert(info.sandbox_mode == AI_SANDBOX_WORKSPACE_WRITE);

    char* esc_res = NULL;
    assert(runner_broker_dispatch_tool(101,
                                       rid_clamp,
                                       "call_esc_1",
                                       "shell_exec",
                                       "{}",
                                       AI_SANDBOX_DANGER_FULL_ACCESS,
                                       NULL,
                                       1000,
                                       NULL,
                                       NULL,
                                       NULL,
                                       &esc_res) == -1);
    assert(esc_res != NULL && strstr(esc_res, "sandbox_escalation_denied") != NULL);
    free(esc_res);
    assert(runner_broker_unregister(101, rid_clamp) == 0);

    assert(setenv("PICO_RUNNER_MAX_SANDBOX_MODE", "read-only", 1) == 0);
    char rid_ro[64] = {0};
    assert(runner_broker_register(
               101, "ro", "dev", "linux", "/tmp/ws", "ctx", AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, rid_ro, sizeof(rid_ro)) == 0);
    assert(runner_broker_get(101, rid_ro, &info) == 0);
    assert(info.sandbox_mode == AI_SANDBOX_READ_ONLY);

    esc_res = NULL;
    assert(runner_broker_dispatch_tool(101,
                                       rid_ro,
                                       "call_esc_2",
                                       "write_file",
                                       "{}",
                                       AI_SANDBOX_WORKSPACE_WRITE,
                                       NULL,
                                       1000,
                                       NULL,
                                       NULL,
                                       NULL,
                                       &esc_res) == -1);
    assert(esc_res != NULL && strstr(esc_res, "sandbox_escalation_denied") != NULL);
    free(esc_res);
    assert(runner_broker_unregister(101, rid_ro) == 0);

    assert(setenv("PICO_RUNNER_MAX_SANDBOX_MODE", "danger-full-access", 1) == 0);
    char rid_full[64] = {0};
    assert(runner_broker_register(
               101, "full", "dev", "linux", "/tmp/ws", "ctx", AI_SANDBOX_DANGER_FULL_ACCESS, AI_APPROVAL_ON_REQUEST, rid_full, sizeof(rid_full)) == 0);
    assert(runner_broker_get(101, rid_full, &info) == 0);
    assert(info.sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    assert(runner_broker_unregister(101, rid_full) == 0);
    unsetenv("PICO_RUNNER_MAX_SANDBOX_MODE");

    /* Per-user runner quota rejects 9th runner while another user can still register */
    char quota_ids[8][64];
    for (int i = 0; i < 8; i++) {
        memset(quota_ids[i], 0, sizeof(quota_ids[i]));
        assert(runner_broker_register(
                   303, "q", "dev", "linux", "/tmp/ws", "ctx", AI_SANDBOX_READ_ONLY, AI_APPROVAL_ON_REQUEST, quota_ids[i], sizeof(quota_ids[i])) == 0);
    }
    char extra_id[64] = {0};
    assert(runner_broker_register(
               303, "q9", "dev", "linux", "/tmp/ws", "ctx", AI_SANDBOX_READ_ONLY, AI_APPROVAL_ON_REQUEST, extra_id, sizeof(extra_id)) != 0);
    char other_id[64] = {0};
    assert(runner_broker_register(
               404, "other", "dev", "linux", "/tmp/ws", "ctx", AI_SANDBOX_READ_ONLY, AI_APPROVAL_ON_REQUEST, other_id, sizeof(other_id)) == 0);

    /* Concurrent poll limit: second long-poll returns quickly without blocking */
    runner_broker_set_max_concurrent_polls(1);
    poller_arg_t p_block = {.user_id = 303};
    snprintf(p_block.runner_id, sizeof(p_block.runner_id), "%s", quota_ids[0]);
    pthread_t pbt;
    assert(pthread_create(&pbt, NULL, poller_thread, &p_block) == 0);
    usleep(50000); /* Ensure first poller enters timedwait */

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    char* fast_job = NULL;
    assert(runner_broker_poll_job(404, other_id, 3000, &fast_job) == 0);
    assert(fast_job == NULL);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
    assert(elapsed_ms < 500);

    char* p_res = NULL;
    assert(runner_broker_dispatch_tool(303,
                                       quota_ids[0],
                                       "call_q1",
                                       "read_file",
                                       "{}",
                                       AI_SANDBOX_READ_ONLY,
                                       NULL,
                                       3000,
                                       NULL,
                                       NULL,
                                       NULL,
                                       &p_res) == 0);
    pthread_join(pbt, NULL);
    free(p_res);
    runner_broker_set_max_concurrent_polls(0);

    for (int i = 0; i < 8; i++) {
        assert(runner_broker_unregister(303, quota_ids[i]) == 0);
    }
    assert(runner_broker_unregister(404, other_id) == 0);

    runner_broker_shutdown();
    printf("ALL test_runner_broker assertions PASSED\n");
    return 0;
}
