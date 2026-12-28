#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/host/thread_host_automations_internal.h"
#include "services/ai/coding/worktree/coding_worktree.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define AUTO_TICK_MAX_DUE 16
#define AUTO_TICK_MAX_SLEEP_MS 5000

/* Due-time computation is implemented in thread_host_automation_cron.c. */
static void th_scheduler_tick(thread_host_t* h);


/* Collect orphan worktree removal targets under h->lock, then delete them
 * with the lock released: coding_worktree_list / coding_worktree_remove
 * each spawn a blocking git subprocess and must not run while holding the
 * host lock, or every concurrent RPC would stall behind them. */
static void
th_scheduler_reap_orphan_worktrees(thread_host_t* h)
{
    char (*targets)[PATH_MAX] = malloc(sizeof *targets * 128);
    char (*names)[128] = malloc(sizeof *names * 128);
    size_t target_count = 0;
    for (size_t i = 0; i < h->automation_count && target_count < 128; i++) {
        const th_automation_t* a = &h->automations[i];
        if (strcmp(a->worktree_mode, "dedicated") != 0 || !a->project_path[0]) {
            continue;
        }
        coding_worktree_info_t list[128];
        size_t n = coding_worktree_list(a->project_path, list, 128, NULL, NULL, 0);
        for (size_t k = 0; k < n && target_count < 128; k++) {
            if (strncmp(list[k].name, "automation-", 11) != 0) {
                continue;
            }
            bool referenced = false;
            for (size_t ri = 0; ri < h->run_count; ri++) {
                if (strcmp(h->runs[ri].worktree_name, list[k].name) == 0 &&
                    strcmp(h->runs[ri].status, "running") == 0) {
                    referenced = true;
                    break;
                }
            }
            if (referenced) {
                continue;
            }
            memcpy(targets[target_count], a->project_path, PATH_MAX);
            memcpy(names[target_count], list[k].name, sizeof(names[0]));
            target_count++;
        }
    }
    pthread_mutex_unlock(&h->lock);
    for (size_t i = 0; i < target_count; i++) {
        (void)coding_worktree_remove(targets[i], names[i], true, false, NULL, 0);
    }
    free(targets);
    free(names);
}

static void
th_scheduler_mark_heartbeat(thread_host_t* h, int64_t now)
{
    h->last_heartbeat_ms = now;
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_int(p, "nowMs", now);
    size_t due = 0, running = 0;
    for (size_t i = 0; i < h->automation_count; i++) {
        const th_automation_t* a = &h->automations[i];
        if (a->enabled && a->next_run_ms > 0 && a->next_run_ms <= now) {
            due++;
        }
    }
    for (size_t i = 0; i < h->run_count; i++) {
        if (strcmp(h->runs[i].status, "running") == 0) {
            running++;
        }
        if (strcmp(h->runs[i].status, "pending") == 0) {
            due++;
        }
    }
    csilk_json_add_int(p, "dueCount", (int64_t)due);
    csilk_json_add_int(p, "runningCount", (int64_t)running);
    th_send_notification(h, "workspace/automation/heartbeat", p);
}

void
th_automation_kick_scheduler(thread_host_t* h)
{
    pthread_mutex_lock(&h->lock);
    pthread_cond_signal(&h->sched_cond);
    pthread_mutex_unlock(&h->lock);
}

/* Run lifecycle is implemented in thread_host_automation_run.c. */


static void
th_scheduler_tick(thread_host_t* h)
{
    int64_t now = th_automation_now_ms();
    if (h->last_heartbeat_ms == 0 ||
        now - h->last_heartbeat_ms >= h->heartbeat_interval_ms) {
        th_scheduler_mark_heartbeat(h, now);
    }
    for (int fired = 0; fired < AUTO_TICK_MAX_DUE; fired++) {
        th_run_t run;
        memset(&run, 0, sizeof(run));
        bool found = false;
        pthread_mutex_lock(&h->lock);
        /* Consume any pending run created by runNow before scheduled ones. */
        for (size_t ri = 0; ri < h->run_count; ri++) {
            if (strcmp(h->runs[ri].status, "pending") == 0) {
                run = h->runs[ri];
                found = true;
                break;
            }
        }
        if (found) {
            pthread_mutex_unlock(&h->lock);
            th_auto_run_execute(h, &run);
            continue;
        }
        size_t best = 0;
        int64_t best_due = 0;
        for (size_t i = 0; i < h->automation_count; i++) {
            th_automation_t* a = &h->automations[i];
            if (!a->enabled || a->next_run_ms <= 0 || a->next_run_ms > now) {
                continue;
            }
            if (found && a->next_run_ms >= best_due) {
                continue;
            }
            bool ok = false;
            int64_t next = th_schedule_next_after(a->schedule_kind, a->schedule_expr,
                                                  a->schedule_tz, now, &ok);
            if (!ok) {
                continue;
            }
            found = true;
            best = i;
            best_due = a->next_run_ms;
            /* Advance immediately to avoid double-fire. */
            if (strcmp(a->schedule_kind, "once") == 0) {
                a->next_run_ms = 0;
                a->enabled = false;
            } else {
                a->next_run_ms = next;
            }
            a->last_run_ms = now;
            (void)best;
            size_t ridx = h->run_count < APP_HOST_MAX_RUNS ? h->run_count : APP_HOST_MAX_RUNS - 1;
            if (h->run_count == APP_HOST_MAX_RUNS) {
                if (strcmp(h->runs[0].status, "running") == 0) {
                    /* Oldest slot is still in use: drop this pending run
                     * rather than evict a live entry (its worktree is
                     * referenced by the reap scan). */
                    pthread_mutex_unlock(&h->lock);
                    found = false;
                    break;
                }
                memmove(&h->runs[0], &h->runs[1],
                        (APP_HOST_MAX_RUNS - 1) * sizeof(th_run_t));
                ridx = APP_HOST_MAX_RUNS - 1;
                h->run_count = APP_HOST_MAX_RUNS;
            }
            h->run_count = ridx + 1;
            th_run_t* r = &h->runs[ridx];
            memset(r, 0, sizeof(*r));
            th_auto_gen_id("run", r->id, sizeof(r->id));
            th_auto_str_copy(r->automation_id, sizeof(r->automation_id), a->id);
            r->started_ms = now;
            th_auto_str_copy(r->status, sizeof(r->status), "pending");
            if (strcmp(a->worktree_mode, "dedicated") == 0) {
                snprintf(r->worktree_name, sizeof(r->worktree_name), "automation-%.12s-%.12s",
                         a->id, r->id);
            }
            run = *r;
        }
        if (found) {
            (void)th_automation_catalog_save_runs(h);
            (void)th_auto_save_automations_locked(h);
            pthread_mutex_unlock(&h->lock);
            th_auto_run_execute(h, &run);
            continue;
        }
        pthread_mutex_unlock(&h->lock);
        break;
    }
}

int64_t
th_scheduler_next_wake_ms(thread_host_t* h, int64_t now)
{
    int64_t next = h->last_heartbeat_ms + h->heartbeat_interval_ms;
    for (size_t i = 0; i < h->automation_count; i++) {
        const th_automation_t* a = &h->automations[i];
        if (a->enabled && a->next_run_ms > 0 && a->next_run_ms < next) {
            next = a->next_run_ms;
        }
    }
    if (next <= now) {
        return now + 200;
    }
    return next;
}

void*
th_scheduler_main(void* arg)
{
    thread_host_t* h = (thread_host_t*)arg;
    /* Reap orphan worktrees: coding_worktree_list/remove spawn blocking git
     * subprocesses, so run them without holding h->lock. */
    {
        int64_t now = th_automation_now_ms();
        th_scheduler_reap_orphan_worktrees(h);
        th_scheduler_mark_heartbeat(h, now);
    }
    for (;;) {
        pthread_mutex_lock(&h->lock);
        if (h->shutdown_requested) {
            pthread_mutex_unlock(&h->lock);
            break;
        }
        int64_t now = th_automation_now_ms();
        int64_t wake = th_scheduler_next_wake_ms(h, now);
        int64_t wait_ms = wake - now;
        if (wait_ms > AUTO_TICK_MAX_SLEEP_MS) {
            wait_ms = AUTO_TICK_MAX_SLEEP_MS;
        }
        if (wait_ms > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += wait_ms / 1000;
            ts.tv_nsec += (wait_ms % 1000) * 1000000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&h->sched_cond, &h->lock, &ts);
        }
        pthread_mutex_unlock(&h->lock);
        th_scheduler_tick(h);
    }
    return NULL;
}

void
th_scheduler_on_turn_done(thread_host_t* h, const char* thread_id, bool had_error)
{
    if (!thread_id || !thread_id[0]) {
        return;
    }
    pthread_mutex_lock(&h->lock);
    th_auto_run_ctx_t* ctx = NULL;
    size_t ctx_idx = 0;
    for (size_t i = 0; i < h->auto_run_count; i++) {
        if (strcmp(h->auto_runs[i].thread_id, thread_id) == 0) {
            ctx = &h->auto_runs[i];
            ctx_idx = i;
            break;
        }
    }
    if (!ctx) {
        pthread_mutex_unlock(&h->lock);
        return;
    }
    th_auto_run_ctx_t snap = *ctx;
    size_t run_idx = 0;
    bool run_found = false;
    for (size_t i = 0; i < h->run_count; i++) {
        if (strcmp(h->runs[i].id, snap.run_id) == 0) {
            run_idx = i;
            run_found = true;
            break;
        }
    }
    if (!run_found) {
        pthread_mutex_unlock(&h->lock);
        return;
    }
    int64_t now = th_automation_now_ms();
    th_run_t* r = &h->runs[run_idx];
    r->finished_ms = now;
    th_auto_str_copy(r->status, sizeof(r->status), had_error ? "failed" : "done");
    char* summary = th_auto_extract_last_summary(thread_id, sizeof(r->summary));
    if (summary) {
        th_auto_str_copy(r->summary, sizeof(r->summary), summary);
        free(summary);
    }
    if (had_error) {
        th_auto_str_copy(r->error, sizeof(r->error), "turn failed");
    }
    const th_automation_t* a = th_auto_find_automation_locked(h, snap.automation_id);
    bool want_review = false;
    if (a && r->summary[0]) {
        want_review = !a->worktree_auto_cleanup ||
                     (strlen(r->summary) >= 8 && strncmp(r->summary, "[review]", 8) == 0);
    }
    th_run_t run_copy = *r;
    th_automation_t auto_copy;
    memset(&auto_copy, 0, sizeof(auto_copy));
    bool have_auto = false;
    if (a) {
        auto_copy = *a;
        have_auto = true;
    }
    /* Remove completion context before any callback. */
    if (ctx_idx + 1 < h->auto_run_count) {
        memmove(&h->auto_runs[ctx_idx], &h->auto_runs[ctx_idx + 1],
                (h->auto_run_count - ctx_idx - 1) * sizeof(th_auto_run_ctx_t));
    }
    h->auto_run_count--;
    (void)th_automation_catalog_save_runs(h);
    pthread_mutex_unlock(&h->lock);
    /* Worktree cleanup for successful dedicated runs runs lock-free: the
     * coding_worktree_remove git subprocess must not hold h->lock, and a
     * concurrent scheduler reap already refuses to touch referenced or
     * completed runs. */
    if (run_copy.worktree_name[0] && !had_error && have_auto &&
        auto_copy.worktree_auto_cleanup && !want_review && auto_copy.project_path[0]) {
        char errbuf[256] = {0};
        int rc = coding_worktree_remove(auto_copy.project_path, run_copy.worktree_name,
                                        true, false, errbuf, sizeof(errbuf));
        if (rc == 0) {
            run_copy.worktree_removed = true;
        }
    }
    if (want_review && have_auto) {
        th_auto_enqueue_review(h, &auto_copy, &run_copy, run_copy.summary);
    }
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_object(p, "run", th_auto_run_to_json(&run_copy));
    th_send_notification(h, "workspace/automation/runUpdated", p);
    th_automation_kick_scheduler(h);
}
