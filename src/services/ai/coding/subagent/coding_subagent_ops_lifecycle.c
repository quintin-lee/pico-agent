#include "services/ai/coding/subagent/coding_subagent_priv.h"

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SA_ARCHIVE_MAX 16

typedef struct {
    bool                 used;
    char                 agent_id[32];
    char                 role[64];
    char                 nickname[64];
    char                 parent_agent_id[32];
    char                 task_preview[256];
    char                 workspace_root[PATH_MAX];
    char                 base_workspace_root[PATH_MAX];
    ai_sandbox_mode_t    sandbox_mode;
    ai_approval_policy_t approval_policy;
    char                 provider_id[64];
    char                 model_name[128];
    char                 reasoning_effort[16];
    char                 allowed_tools[512];
    char                 disallowed_tools[512];
    char                 system_prompt[4096];
    bool                 enable_web_search;
    bool                 downgraded;
    bool                 auto_routed_role;
    int64_t              user_id;
    int                  depth;
    int                  max_depth;
    int                  max_turns;
    int                  turns_completed;
    int                  iterations_done;
    int                  tool_calls_count;
    int                  prompt_tokens;
    int                  completion_tokens;
    int                  total_tokens;
    double               total_cost;
    int64_t              started_at;
    int64_t              updated_at;
    int64_t              finished_at;
    csilk_json_t*        history;
    char*                last_summary;
} subagent_archive_entry_t;

static subagent_archive_entry_t s_sa_archive[SA_ARCHIVE_MAX];
static size_t                   s_sa_archive_next = 0;

static void
archive_free_entry_locked(subagent_archive_entry_t* e)
{
    if (!e) {
        return;
    }
    if (e->history) {
        csilk_json_free(e->history);
        e->history = NULL;
    }
    free(e->last_summary);
    e->last_summary = NULL;
    memset(e, 0, sizeof(*e));
}

static void
archive_clear_all_locked(void)
{
    for (size_t i = 0; i < SA_ARCHIVE_MAX; i++) {
        if (s_sa_archive[i].used) {
            archive_free_entry_locked(&s_sa_archive[i]);
        }
    }
    s_sa_archive_next = 0;
}

static void
archive_snapshot_slot_locked(const subagent_slot_t* s)
{
    if (!s || !s->used || !s->agent_id[0]) {
        return;
    }
    size_t idx = s_sa_archive_next;
    for (size_t i = 0; i < SA_ARCHIVE_MAX; i++) {
        if (s_sa_archive[i].used && strcmp(s_sa_archive[i].agent_id, s->agent_id) == 0) {
            idx = i;
            break;
        }
    }
    if (idx == s_sa_archive_next) {
        s_sa_archive_next = (s_sa_archive_next + 1) % SA_ARCHIVE_MAX;
    }
    subagent_archive_entry_t* e = &s_sa_archive[idx];
    archive_free_entry_locked(e);
    e->used = true;
    snprintf(e->agent_id, sizeof(e->agent_id), "%s", s->agent_id);
    snprintf(e->role, sizeof(e->role), "%s", s->role);
    snprintf(e->nickname, sizeof(e->nickname), "%s", s->nickname);
    snprintf(e->parent_agent_id, sizeof(e->parent_agent_id), "%s", s->parent_agent_id);
    snprintf(e->task_preview, sizeof(e->task_preview), "%s", s->task_preview);
    snprintf(e->workspace_root,
             sizeof(e->workspace_root),
             "%s",
             s->base_workspace_root[0] ? s->base_workspace_root : s->workspace_root);
    snprintf(e->base_workspace_root, sizeof(e->base_workspace_root), "%s", s->base_workspace_root);
    e->sandbox_mode = s->sandbox_mode;
    e->approval_policy = s->approval_policy;
    snprintf(e->provider_id, sizeof(e->provider_id), "%s", s->provider_id);
    snprintf(e->model_name, sizeof(e->model_name), "%s", s->model_name);
    snprintf(e->reasoning_effort, sizeof(e->reasoning_effort), "%s", s->reasoning_effort);
    snprintf(e->allowed_tools, sizeof(e->allowed_tools), "%s", s->allowed_tools);
    snprintf(e->disallowed_tools, sizeof(e->disallowed_tools), "%s", s->disallowed_tools);
    snprintf(e->system_prompt, sizeof(e->system_prompt), "%s", s->system_prompt);
    e->enable_web_search = s->enable_web_search;
    e->downgraded = s->downgraded;
    e->auto_routed_role = s->auto_routed_role;
    e->user_id = s->user_id;
    e->depth = s->depth;
    e->max_depth = s->max_depth;
    e->max_turns = s->max_turns;
    e->turns_completed = s->turns_completed;
    e->iterations_done = s->iterations_done;
    e->tool_calls_count = s->tool_calls_count;
    e->prompt_tokens = s->prompt_tokens;
    e->completion_tokens = s->completion_tokens;
    e->total_tokens = s->total_tokens;
    e->total_cost = s->total_cost;
    e->started_at = s->started_at;
    e->updated_at = s->updated_at;
    e->finished_at = s->finished_at;
    e->history = s->history ? csilk_json_copy(s->history) : csilk_json_array();
    e->last_summary = s->last_summary ? strdup(s->last_summary) : NULL;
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
        char rm_base[PATH_MAX] = {0};
        char rm_wt[PATH_MAX] = {0};
        pthread_mutex_lock(&g_coding_sa_lock);
        if (g_coding_sa_slots[idxs[k]].used && g_coding_sa_slots[idxs[k]].generation == gens[k]) {
            if (!all) {
                archive_snapshot_slot_locked(&g_coding_sa_slots[idxs[k]]);
            }
            coding_sa_slot_free_contents_locked(&g_coding_sa_slots[idxs[k]],
                                                rm_base,
                                                sizeof(rm_base),
                                                rm_wt,
                                                sizeof(rm_wt));
        }
        pthread_cond_broadcast(&g_coding_sa_cond);
        pthread_mutex_unlock(&g_coding_sa_lock);
        if (rm_wt[0]) {
            coding_sa_remove_worktree(rm_base, rm_wt);
        }
        coding_sa_emit_event("closed", &closed_infos[k], "closed");
    }
    return 0;
}

int
coding_subagent_resume(const char*             agent_id,
                       coding_subagent_info_t* out_info,
                       char*                   err_buf,
                       size_t                  err_cap)
{
    if (!agent_id || !agent_id[0]) {
        coding_sa_set_err(err_buf, err_cap, "agent_id is required");
        return -1;
    }

    pthread_mutex_lock(&g_coding_sa_lock);
    int active_idx = coding_sa_find_slot_by_id_locked(agent_id);
    if (active_idx >= 0) {
        if (out_info) {
            coding_sa_slot_snapshot_info_locked(&g_coding_sa_slots[active_idx], out_info);
        }
        pthread_mutex_unlock(&g_coding_sa_lock);
        return 0;
    }

    int arch_idx = -1;
    for (size_t i = 0; i < SA_ARCHIVE_MAX; i++) {
        if (s_sa_archive[i].used && strcmp(s_sa_archive[i].agent_id, agent_id) == 0) {
            arch_idx = (int)i;
            break;
        }
    }
    if (arch_idx < 0) {
        pthread_mutex_unlock(&g_coding_sa_lock);
        coding_sa_set_err(err_buf, err_cap, "archived agent not found");
        return -1;
    }

    int     slot_idx = -1;
    int     evict_idx = -1;
    int64_t oldest_fin = INT64_MAX;
    char    evict_rm_base[PATH_MAX] = {0};
    char    evict_rm_wt[PATH_MAX] = {0};
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (!g_coding_sa_slots[i].used) {
            slot_idx = i;
            break;
        }
        if (g_coding_sa_slots[i].status != CODING_SUBAGENT_RUNNING &&
            g_coding_sa_slots[i].finished_at < oldest_fin) {
            oldest_fin = g_coding_sa_slots[i].finished_at;
            evict_idx = i;
        }
    }
    if (slot_idx < 0) {
        if (evict_idx < 0) {
            pthread_mutex_unlock(&g_coding_sa_lock);
            coding_sa_set_err(err_buf, err_cap, "no available subagent slot to resume");
            return -1;
        }
        slot_idx = evict_idx;
        unsigned ev_gen = g_coding_sa_slots[slot_idx].generation;
        if (g_coding_sa_slots[slot_idx].has_thread) {
            pthread_mutex_unlock(&g_coding_sa_lock);
            coding_sa_join_slot_thread_unlocked(slot_idx, ev_gen);
            pthread_mutex_lock(&g_coding_sa_lock);
            /* Re-verify archive entry still exists after relock */
            arch_idx = -1;
            for (size_t i = 0; i < SA_ARCHIVE_MAX; i++) {
                if (s_sa_archive[i].used && strcmp(s_sa_archive[i].agent_id, agent_id) == 0) {
                    arch_idx = (int)i;
                    break;
                }
            }
            if (arch_idx < 0) {
                pthread_mutex_unlock(&g_coding_sa_lock);
                coding_sa_set_err(err_buf, err_cap, "archived agent no longer available");
                return -1;
            }
            if (g_coding_sa_slots[slot_idx].used &&
                (g_coding_sa_slots[slot_idx].generation != ev_gen ||
                 g_coding_sa_slots[slot_idx].status == CODING_SUBAGENT_RUNNING)) {
                pthread_mutex_unlock(&g_coding_sa_lock);
                coding_sa_set_err(err_buf, err_cap, "subagent slot became busy; retry");
                return -1;
            }
        }
        if (g_coding_sa_slots[slot_idx].used) {
            coding_sa_slot_free_contents_locked(&g_coding_sa_slots[slot_idx],
                                                evict_rm_base,
                                                sizeof(evict_rm_base),
                                                evict_rm_wt,
                                                sizeof(evict_rm_wt));
        }
    }

    subagent_archive_entry_t* e = &s_sa_archive[arch_idx];
    subagent_slot_t*          s = &g_coding_sa_slots[slot_idx];
    memset(s, 0, sizeof(*s));
    s->used = true;
    s->generation = g_coding_sa_next_gen++;
    atomic_init(&s->cancel_flag, false);
    snprintf(s->agent_id, sizeof(s->agent_id), "%s", e->agent_id);
    snprintf(s->role, sizeof(s->role), "%s", e->role);
    snprintf(s->nickname, sizeof(s->nickname), "%s", e->nickname);
    snprintf(s->parent_agent_id, sizeof(s->parent_agent_id), "%s", e->parent_agent_id);
    snprintf(s->task_preview, sizeof(s->task_preview), "%s", e->task_preview);
    snprintf(s->workspace_root, sizeof(s->workspace_root), "%s", e->workspace_root);
    snprintf(s->base_workspace_root, sizeof(s->base_workspace_root), "%s", e->base_workspace_root);
    s->sandbox_mode = e->sandbox_mode;
    s->approval_policy = e->approval_policy;
    snprintf(s->provider_id, sizeof(s->provider_id), "%s", e->provider_id);
    snprintf(s->model_name, sizeof(s->model_name), "%s", e->model_name);
    snprintf(s->reasoning_effort, sizeof(s->reasoning_effort), "%s", e->reasoning_effort);
    snprintf(s->allowed_tools, sizeof(s->allowed_tools), "%s", e->allowed_tools);
    snprintf(s->disallowed_tools, sizeof(s->disallowed_tools), "%s", e->disallowed_tools);
    snprintf(s->system_prompt, sizeof(s->system_prompt), "%s", e->system_prompt);
    s->enable_web_search = e->enable_web_search;
    s->downgraded = e->downgraded;
    s->auto_routed_role = e->auto_routed_role;
    s->user_id = e->user_id;
    s->depth = e->depth;
    s->max_depth = e->max_depth;
    s->max_turns = e->max_turns;
    s->status = CODING_SUBAGENT_COMPLETED;
    s->turns_completed = e->turns_completed;
    s->iterations_done = e->iterations_done;
    s->tool_calls_count = e->tool_calls_count;
    s->prompt_tokens = e->prompt_tokens;
    s->completion_tokens = e->completion_tokens;
    s->total_tokens = e->total_tokens;
    s->total_cost = e->total_cost;
    s->started_at = e->started_at;
    s->updated_at = coding_sa_now_unix();
    s->finished_at = e->finished_at;
    s->history = e->history;
    e->history = NULL;
    s->last_summary = e->last_summary;
    e->last_summary = NULL;
    archive_free_entry_locked(e);

    coding_subagent_info_t ev_info;
    coding_sa_slot_snapshot_info_locked(s, &ev_info);
    if (out_info) {
        *out_info = ev_info;
    }
    pthread_mutex_unlock(&g_coding_sa_lock);
    if (evict_rm_wt[0]) {
        coding_sa_remove_worktree(evict_rm_base, evict_rm_wt);
    }
    coding_sa_emit_event("resumed", &ev_info, "resumed");
    return 0;
}

void
coding_subagent_shutdown_all(void)
{
    (void)coding_subagent_close("all", NULL, 0);
    pthread_mutex_lock(&g_coding_sa_lock);
    archive_clear_all_locked();
    pthread_mutex_unlock(&g_coding_sa_lock);
}
