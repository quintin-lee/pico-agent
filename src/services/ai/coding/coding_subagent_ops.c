#include "services/ai/coding/coding_subagent_priv.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int
coding_subagent_send_cancel(const char*             agent_id,
                            const char*             message,
                            bool                    wait,
                            int                     timeout_ms,
                            coding_subagent_info_t* out_info,
                            char**                  out_summary,
                            bool*                   out_steered,
                            const volatile bool*    cancel_token,
                            char*                   err_buf,
                            size_t                  err_cap)
{
    if (out_summary) {
        *out_summary = NULL;
    }
    if (out_steered) {
        *out_steered = false;
    }
    if (!agent_id || !agent_id[0] || !message || !message[0]) {
        coding_sa_set_err(err_buf, err_cap, "agent_id and message are required");
        return -1;
    }
    if (timeout_ms <= 0) {
        timeout_ms = SA_DEFAULT_WAIT_MS;
    }
    if (timeout_ms < SA_MIN_WAIT_MS) {
        timeout_ms = SA_MIN_WAIT_MS;
    }
    if (timeout_ms > SA_MAX_WAIT_MS) {
        timeout_ms = SA_MAX_WAIT_MS;
    }

    pthread_mutex_lock(&g_coding_sa_lock);
    int idx = coding_sa_find_slot_by_id_locked(agent_id);
    if (idx < 0) {
        pthread_mutex_unlock(&g_coding_sa_lock);
        coding_sa_set_err(err_buf, err_cap, "agent not found");
        return -1;
    }
    subagent_slot_t* s = &g_coding_sa_slots[idx];
    unsigned         gen = s->generation;

    if (s->status == CODING_SUBAGENT_RUNNING) {
        /* Steer running agent at next tool boundary */
        snprintf(s->pending_steer, sizeof(s->pending_steer), "%s", message);
        s->has_pending_steer = true;
        s->updated_at = coding_sa_now_unix();
        coding_subagent_info_t ev_info;
        coding_sa_slot_snapshot_info_locked(s, &ev_info);
        pthread_mutex_unlock(&g_coding_sa_lock);

        if (out_steered) {
            *out_steered = true;
        }
        coding_sa_emit_event("steered", &ev_info, message);

        if (wait) {
            const char* ids[1] = {agent_id};
            size_t      cnt = 0;
            bool        timed_out = false;
            return coding_subagent_wait_cancel(ids,
                                               1,
                                               true,
                                               timeout_ms,
                                               out_info,
                                               out_summary,
                                               1,
                                               &cnt,
                                               &timed_out,
                                               cancel_token,
                                               err_buf,
                                               err_cap);
        }
        if (out_info) {
            *out_info = ev_info;
        }
        return 0;
    }

    /* Slot is finished: join any prior worker thread before reusing */
    if (s->has_thread) {
        pthread_t old_th = s->thread;
        s->has_thread = false;
        pthread_mutex_unlock(&g_coding_sa_lock);
        pthread_join(old_th, NULL);
        pthread_mutex_lock(&g_coding_sa_lock);
        s = &g_coding_sa_slots[idx];
        if (!s->used || s->generation != gen) {
            pthread_mutex_unlock(&g_coding_sa_lock);
            coding_sa_set_err(err_buf, err_cap, "agent was closed");
            return -1;
        }
    }

    /* Enforce max_concurrent */
    int running_count = 0;
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (g_coding_sa_slots[i].used && g_coding_sa_slots[i].status == CODING_SUBAGENT_RUNNING) {
            running_count++;
        }
    }
    if (running_count >= g_coding_sa_max_concurrent) {
        pthread_mutex_unlock(&g_coding_sa_lock);
        char msg[128];
        snprintf(msg,
                 sizeof(msg),
                 "subagent_concurrency_limit: %d/%d subagents currently running",
                 running_count,
                 g_coding_sa_max_concurrent);
        coding_sa_set_err(err_buf, err_cap, msg);
        return -1;
    }

    atomic_store(&s->cancel_flag, false);
    s->cancel_requested = false;
    s->thread_exited = false;
    s->status = CODING_SUBAGENT_RUNNING;
    s->error[0] = '\0';
    s->current_tool[0] = '\0';
    s->updated_at = coding_sa_now_unix();
    if (!s->history) {
        s->history = csilk_json_array();
    }
    csilk_json_t* umsg = csilk_json_object();
    csilk_json_add_string(umsg, "role", "user");
    csilk_json_add_string(umsg, "content", message);
    csilk_json_array_append(s->history, umsg);

    subagent_thread_arg_t* targ = (subagent_thread_arg_t*)calloc(1, sizeof(*targ));
    if (!targ) {
        s->status = CODING_SUBAGENT_FAILED;
        snprintf(s->error, sizeof(s->error), "out of memory");
        pthread_mutex_unlock(&g_coding_sa_lock);
        coding_sa_set_err(err_buf, err_cap, "out of memory");
        return -1;
    }
    targ->slot_idx = idx;
    targ->generation = gen;

    pthread_t th;
    if (pthread_create(&th, NULL, coding_sa_worker_thread, targ) != 0) {
        free(targ);
        s->status = CODING_SUBAGENT_FAILED;
        snprintf(s->error, sizeof(s->error), "failed to create worker thread");
        pthread_mutex_unlock(&g_coding_sa_lock);
        coding_sa_set_err(err_buf, err_cap, "failed to create worker thread");
        return -1;
    }
    s->thread = th;
    s->has_thread = true;
    if (out_info) {
        coding_sa_slot_snapshot_info_locked(s, out_info);
    }
    pthread_mutex_unlock(&g_coding_sa_lock);

    if (wait) {
        const char* ids[1] = {agent_id};
        size_t      cnt = 0;
        bool        timed_out = false;
        return coding_subagent_wait_cancel(ids,
                                           1,
                                           true,
                                           timeout_ms,
                                           out_info,
                                           out_summary,
                                           1,
                                           &cnt,
                                           &timed_out,
                                           cancel_token,
                                           err_buf,
                                           err_cap);
    }
    return 0;
}

int
coding_subagent_send(const char*             agent_id,
                     const char*             message,
                     bool                    wait,
                     int                     timeout_ms,
                     coding_subagent_info_t* out_info,
                     char**                  out_summary,
                     bool*                   out_steered,
                     char*                   err_buf,
                     size_t                  err_cap)
{
    return coding_subagent_send_cancel(
        agent_id, message, wait, timeout_ms, out_info, out_summary, out_steered, NULL, err_buf, err_cap);
}

int
coding_subagent_wait_cancel(const char* const*      agent_ids,
                            size_t                  id_count,
                            bool                    wait_all,
                            int                     timeout_ms,
                            coding_subagent_info_t* out_infos,
                            char**                  out_summaries,
                            size_t                  max_items,
                            size_t*                 out_count,
                            bool*                   out_timed_out,
                            const volatile bool*    cancel_token,
                            char*                   err_buf,
                            size_t                  err_cap)
{
    if (out_count) {
        *out_count = 0;
    }
    if (out_timed_out) {
        *out_timed_out = false;
    }
    if (timeout_ms <= 0) {
        timeout_ms = SA_DEFAULT_WAIT_MS;
    }
    if (timeout_ms < SA_MIN_WAIT_MS) {
        timeout_ms = SA_MIN_WAIT_MS;
    }
    if (timeout_ms > SA_MAX_WAIT_MS) {
        timeout_ms = SA_MAX_WAIT_MS;
    }

    struct timespec deadline;
    coding_sa_make_abs_deadline(&deadline, timeout_ms);

    int      tracked_idx[CODING_SUBAGENT_MAX_SLOTS];
    unsigned tracked_gen[CODING_SUBAGENT_MAX_SLOTS];
    size_t   tracked_n = 0;

    pthread_mutex_lock(&g_coding_sa_lock);
    if (agent_ids && id_count > 0) {
        for (size_t i = 0; i < id_count && tracked_n < CODING_SUBAGENT_MAX_SLOTS; i++) {
            int idx = coding_sa_find_slot_by_id_locked(agent_ids[i]);
            if (idx < 0) {
                pthread_mutex_unlock(&g_coding_sa_lock);
                coding_sa_set_err(err_buf, err_cap, "agent not found");
                return -1;
            }
            bool dup = false;
            for (size_t k = 0; k < tracked_n; k++) {
                if (tracked_idx[k] == idx) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                tracked_idx[tracked_n] = idx;
                tracked_gen[tracked_n] = g_coding_sa_slots[idx].generation;
                tracked_n++;
            }
        }
    } else {
        for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS && tracked_n < CODING_SUBAGENT_MAX_SLOTS; i++) {
            if (g_coding_sa_slots[i].used) {
                tracked_idx[tracked_n] = i;
                tracked_gen[tracked_n] = g_coding_sa_slots[i].generation;
                tracked_n++;
            }
        }
    }

    bool timed_out = false;
    bool cancelled = false;
    while (tracked_n > 0) {
        if (cancel_token && *cancel_token) {
            cancelled = true;
            for (size_t k = 0; k < tracked_n; k++) {
                int idx = tracked_idx[k];
                if (g_coding_sa_slots[idx].used && g_coding_sa_slots[idx].generation == tracked_gen[k] &&
                    g_coding_sa_slots[idx].status == CODING_SUBAGENT_RUNNING) {
                    atomic_store(&g_coding_sa_slots[idx].cancel_flag, true);
                    g_coding_sa_slots[idx].cancel_requested = true;
                }
            }
            pthread_cond_broadcast(&g_coding_sa_cond);
            break;
        }
        size_t done_n = 0;
        for (size_t k = 0; k < tracked_n; k++) {
            int idx = tracked_idx[k];
            if (!g_coding_sa_slots[idx].used || g_coding_sa_slots[idx].generation != tracked_gen[k] ||
                g_coding_sa_slots[idx].status != CODING_SUBAGENT_RUNNING) {
                done_n++;
            }
        }
        if ((wait_all && done_n == tracked_n) || (!wait_all && done_n > 0)) {
            break;
        }
        struct timespec now_ts;
        clock_gettime(CLOCK_REALTIME, &now_ts);
        if (coding_sa_timespec_is_reached(&now_ts, &deadline)) {
            timed_out = true;
            break;
        }
        struct timespec slice;
        coding_sa_make_wait_slice(&slice, &deadline, 25L);
        int rc = pthread_cond_timedwait(&g_coding_sa_cond, &g_coding_sa_lock, &slice);
        if (rc == ETIMEDOUT && coding_sa_timespec_is_reached(&slice, &deadline)) {
            timed_out = true;
            break;
        }
    }

    size_t out_n = 0;
    for (size_t k = 0; k < tracked_n && out_n < max_items; k++) {
        int idx = tracked_idx[k];
        if (!g_coding_sa_slots[idx].used || g_coding_sa_slots[idx].generation != tracked_gen[k]) {
            continue;
        }
        if (out_infos) {
            coding_sa_slot_snapshot_info_locked(&g_coding_sa_slots[idx], &out_infos[out_n]);
        }
        if (out_summaries) {
            out_summaries[out_n] =
                strdup(g_coding_sa_slots[idx].last_summary ? g_coding_sa_slots[idx].last_summary : "");
        }
        out_n++;
    }
    pthread_mutex_unlock(&g_coding_sa_lock);

    if (out_count) {
        *out_count = out_n;
    }
    if (out_timed_out) {
        *out_timed_out = timed_out;
    }
    if (cancelled) {
        coding_sa_set_err(err_buf, err_cap, "cancelled");
        return -1;
    }
    return 0;
}

int
coding_subagent_wait(const char* const*      agent_ids,
                     size_t                  id_count,
                     bool                    wait_all,
                     int                     timeout_ms,
                     coding_subagent_info_t* out_infos,
                     char**                  out_summaries,
                     size_t                  max_items,
                     size_t*                 out_count,
                     bool*                   out_timed_out,
                     char*                   err_buf,
                     size_t                  err_cap)
{
    return coding_subagent_wait_cancel(agent_ids,
                                       id_count,
                                       wait_all,
                                       timeout_ms,
                                       out_infos,
                                       out_summaries,
                                       max_items,
                                       out_count,
                                       out_timed_out,
                                       NULL,
                                       err_buf,
                                       err_cap);
}

size_t
coding_subagent_list(coding_subagent_info_t* out_infos, size_t max_items)
{
    if (!out_infos || max_items == 0) {
        return 0;
    }
    size_t count = 0;
    pthread_mutex_lock(&g_coding_sa_lock);
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS && count < max_items; i++) {
        if (g_coding_sa_slots[i].used) {
            coding_sa_slot_snapshot_info_locked(&g_coding_sa_slots[i], &out_infos[count++]);
        }
    }
    pthread_mutex_unlock(&g_coding_sa_lock);
    return count;
}

int
coding_subagent_get(const char*             agent_id,
                    coding_subagent_info_t* out_info,
                    char**                  out_summary,
                    char**                  out_log)
{
    if (out_summary) {
        *out_summary = NULL;
    }
    if (out_log) {
        *out_log = NULL;
    }
    pthread_mutex_lock(&g_coding_sa_lock);
    int idx = coding_sa_find_slot_by_id_locked(agent_id);
    if (idx < 0) {
        pthread_mutex_unlock(&g_coding_sa_lock);
        return -1;
    }
    if (out_info) {
        coding_sa_slot_snapshot_info_locked(&g_coding_sa_slots[idx], out_info);
    }
    if (out_summary) {
        *out_summary = strdup(g_coding_sa_slots[idx].last_summary ? g_coding_sa_slots[idx].last_summary : "");
    }
    if (out_log) {
        *out_log = strdup(g_coding_sa_slots[idx].log_buf ? g_coding_sa_slots[idx].log_buf : "");
    }
    pthread_mutex_unlock(&g_coding_sa_lock);
    return 0;
}

int
coding_subagent_cancel(const char* agent_id_or_all, char* err_buf, size_t err_cap)
{
    if (!agent_id_or_all || !agent_id_or_all[0]) {
        coding_sa_set_err(err_buf, err_cap, "agent_id is required");
        return -1;
    }
    bool all = (strcmp(agent_id_or_all, "all") == 0);
    int  matched = 0;

    pthread_mutex_lock(&g_coding_sa_lock);
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (!g_coding_sa_slots[i].used) {
            continue;
        }
        if (!all && strcmp(g_coding_sa_slots[i].agent_id, agent_id_or_all) != 0) {
            continue;
        }
        matched++;
        atomic_store(&g_coding_sa_slots[i].cancel_flag, true);
        g_coding_sa_slots[i].cancel_requested = true;
        pthread_cond_broadcast(&g_coding_sa_cond);
    }
    pthread_mutex_unlock(&g_coding_sa_lock);

    if (!all && matched == 0) {
        coding_sa_set_err(err_buf, err_cap, "agent not found");
        return -1;
    }
    return 0;
}

int
coding_subagent_close(const char* agent_id_or_all, char* err_buf, size_t err_cap)
{
    if (!agent_id_or_all || !agent_id_or_all[0]) {
        coding_sa_set_err(err_buf, err_cap, "agent_id is required");
        return -1;
    }
    bool all = (strcmp(agent_id_or_all, "all") == 0);

    int                    idxs[CODING_SUBAGENT_MAX_SLOTS];
    unsigned               gens[CODING_SUBAGENT_MAX_SLOTS];
    coding_subagent_info_t closed_infos[CODING_SUBAGENT_MAX_SLOTS];
    size_t                 cnt = 0;

    pthread_mutex_lock(&g_coding_sa_lock);
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (!g_coding_sa_slots[i].used) {
            continue;
        }
        if (!all && strcmp(g_coding_sa_slots[i].agent_id, agent_id_or_all) != 0) {
            continue;
        }
        g_coding_sa_slots[i].closing = true;
        atomic_store(&g_coding_sa_slots[i].cancel_flag, true);
        g_coding_sa_slots[i].cancel_requested = true;
        idxs[cnt] = i;
        gens[cnt] = g_coding_sa_slots[i].generation;
        coding_sa_slot_snapshot_info_locked(&g_coding_sa_slots[i], &closed_infos[cnt]);
        cnt++;
    }
    pthread_cond_broadcast(&g_coding_sa_cond);
    pthread_mutex_unlock(&g_coding_sa_lock);

    if (!all && cnt == 0) {
        coding_sa_set_err(err_buf, err_cap, "agent not found");
        return -1;
    }

    for (size_t k = 0; k < cnt; k++) {
        coding_sa_join_slot_thread_unlocked(idxs[k], gens[k]);
        pthread_mutex_lock(&g_coding_sa_lock);
        if (g_coding_sa_slots[idxs[k]].used && g_coding_sa_slots[idxs[k]].generation == gens[k]) {
            coding_sa_slot_free_contents_locked(&g_coding_sa_slots[idxs[k]]);
        }
        pthread_cond_broadcast(&g_coding_sa_cond);
        pthread_mutex_unlock(&g_coding_sa_lock);
        coding_sa_emit_event("closed", &closed_infos[k], "closed");
    }
    return 0;
}

void
coding_subagent_shutdown_all(void)
{
    (void)coding_subagent_close("all", NULL, 0);
}
