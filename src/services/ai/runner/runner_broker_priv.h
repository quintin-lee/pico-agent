#pragma once

#include "services/ai/runner/runner_broker.h"
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RUNNER_MAX_RUNNERS 64
#define RUNNER_MAX_PER_USER 8
#define RUNNER_MAX_JOBS 128
#define RUNNER_MAX_APPROVALS 64
#define RUNNER_STALE_SECONDS 60
#define RUNNER_MAX_POLL_MS 20000

typedef struct {
    bool    in_use;
    bool    claimed;
    bool    completed;
    bool    failed;
    char    job_id[64];
    char    runner_id[64];
    int64_t user_id;
    char    call_id[128];
    char    tool_name[64];
    char*             args_json;
    ai_sandbox_mode_t requested_sandbox;
    char*             result_json;
    char*   output_text;
    char*   diff_path;
    char*   diff_text;
    int64_t created_at;
} runner_job_t;

typedef struct {
    bool                   in_use;
    bool                   resolved;
    int64_t                user_id;
    int64_t                session_id;
    char                   request_id[64];
    ai_approval_decision_t decision;
    char                   feedback[512];
} cloud_approval_t;

extern pthread_mutex_t  runner_broker_priv_lock;
extern pthread_cond_t   runner_broker_priv_cond;
extern bool             runner_broker_priv_shutdown;
extern runner_info_t    runner_broker_priv_runners[RUNNER_MAX_RUNNERS];
extern bool             runner_broker_priv_runner_used[RUNNER_MAX_RUNNERS];
extern bool             runner_broker_priv_runner_polling[RUNNER_MAX_RUNNERS];
extern int              runner_broker_priv_active_polls;
extern int              runner_broker_priv_max_concurrent_polls;
extern runner_job_t     runner_broker_priv_jobs[RUNNER_MAX_JOBS];
extern cloud_approval_t runner_broker_priv_approvals[RUNNER_MAX_APPROVALS];

void runner_broker_priv_gen_id(const char* prefix, char* out, size_t cap);
void runner_broker_priv_free_job_slot_locked(runner_job_t* j);
int  runner_broker_priv_find_runner_idx_locked(int64_t user_id, const char* runner_id);
