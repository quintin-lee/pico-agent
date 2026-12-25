#include "services/ai/coding/subagent/coding_subagent_priv.h"

#include "cli/config/coding_config.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"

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

pthread_mutex_t                    g_coding_sa_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t                     g_coding_sa_cond = PTHREAD_COND_INITIALIZER;
subagent_slot_t                    g_coding_sa_slots[CODING_SUBAGENT_MAX_SLOTS];
unsigned                    g_coding_sa_next_seq = 1;
unsigned                           g_coding_sa_next_gen = 1;
int                                g_coding_sa_max_concurrent = CODING_SUBAGENT_DEFAULT_MAX_CONCURRENT;
int                                g_coding_sa_max_depth = CODING_SUBAGENT_DEFAULT_MAX_DEPTH;
int                                g_coding_sa_default_max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
int                                g_coding_sa_job_max_runtime_sec = 120;
static coding_subagent_auto_mode_t s_auto_mode = CODING_SUBAGENT_AUTO_BALANCED;

static pthread_mutex_t          s_ev_lock = PTHREAD_MUTEX_INITIALIZER;
static coding_subagent_event_cb s_ev_cb = NULL;
static void*                    s_ev_udata = NULL;

 void
coding_sa_set_err(char* buf, size_t cap, const char* msg)
{
    if (buf && cap > 0) {
        snprintf(buf, cap, "%s", msg ? msg : "subagent error");
    }
}

void
coding_subagent_set_auto_mode(coding_subagent_auto_mode_t mode)
{
    pthread_mutex_lock(&g_coding_sa_lock);
    if (mode == CODING_SUBAGENT_AUTO_OFF || mode == CODING_SUBAGENT_AUTO_BALANCED ||
        mode == CODING_SUBAGENT_AUTO_AGGRESSIVE) {
        s_auto_mode = mode;
    }
    pthread_mutex_unlock(&g_coding_sa_lock);
}

coding_subagent_auto_mode_t
coding_subagent_get_auto_mode(void)
{
    pthread_mutex_lock(&g_coding_sa_lock);
    coding_subagent_auto_mode_t m = s_auto_mode;
    pthread_mutex_unlock(&g_coding_sa_lock);
    return m;
}

void
coding_subagent_set_event_callback(coding_subagent_event_cb cb, void* udata)
{
    pthread_mutex_lock(&s_ev_lock);
    s_ev_cb = cb;
    s_ev_udata = udata;
    pthread_mutex_unlock(&s_ev_lock);
}

void
coding_sa_emit_event(const char* event_type, const coding_subagent_info_t* info, const char* detail)
{
    coding_subagent_event_cb cb = NULL;
    void*                    udata = NULL;
    pthread_mutex_lock(&s_ev_lock);
    cb = s_ev_cb;
    udata = s_ev_udata;
    pthread_mutex_unlock(&s_ev_lock);
    if (cb && info) {
        cb(event_type, info, detail ? detail : "", udata);
    }
}

void
coding_subagent_set_limits(int max_concurrent, int max_depth, int default_max_turns)
{
    pthread_mutex_lock(&g_coding_sa_lock);
    if (max_concurrent == 0) {
        g_coding_sa_max_concurrent = CODING_SUBAGENT_DEFAULT_MAX_CONCURRENT;
    } else if (max_concurrent >= 1 && max_concurrent <= 8) {
        g_coding_sa_max_concurrent = max_concurrent;
    }
    if (max_depth == 0) {
        g_coding_sa_max_depth = CODING_SUBAGENT_DEFAULT_MAX_DEPTH;
    } else if (max_depth >= 1 && max_depth <= 3) {
        g_coding_sa_max_depth = max_depth;
    }
    if (default_max_turns == 0) {
        g_coding_sa_default_max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    } else if (default_max_turns >= 1 && default_max_turns <= 30) {
        g_coding_sa_default_max_turns = default_max_turns;
    }
    pthread_mutex_unlock(&g_coding_sa_lock);
}

void
coding_subagent_get_limits(int* out_max_concurrent,
                           int* out_max_depth,
                           int* out_default_max_turns)
{
    pthread_mutex_lock(&g_coding_sa_lock);
    if (out_max_concurrent) {
        *out_max_concurrent = g_coding_sa_max_concurrent;
    }
    if (out_max_depth) {
        *out_max_depth = g_coding_sa_max_depth;
    }
    if (out_default_max_turns) {
        *out_default_max_turns = g_coding_sa_default_max_turns;
    }
    pthread_mutex_unlock(&g_coding_sa_lock);
}

void
coding_subagent_set_job_max_runtime(int seconds)
{
    pthread_mutex_lock(&g_coding_sa_lock);
    if (seconds == 0) {
        g_coding_sa_job_max_runtime_sec = 120;
    } else if (seconds >= 10 && seconds <= 3600) {
        g_coding_sa_job_max_runtime_sec = seconds;
    }
    pthread_mutex_unlock(&g_coding_sa_lock);
}

int
coding_subagent_get_job_max_runtime(void)
{
    pthread_mutex_lock(&g_coding_sa_lock);
    int v = g_coding_sa_job_max_runtime_sec;
    pthread_mutex_unlock(&g_coding_sa_lock);
    return v;
}

/* -------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* -------------------------------------------------------------------------- */

int64_t
coding_sa_now_unix(void)
{
    return (int64_t)time(NULL);
}

 char*
coding_sa_trim_inplace(char* s)
{
    if (!s) {
        return s;
    }
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    return s;
}

 void
coding_sa_strip_quotes_inplace(char* s)
{
    if (!s) {
        return;
    }
    size_t len = strlen(s);
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') ||
                     (s[0] == '\'' && s[len - 1] == '\''))) {
        memmove(s, s + 1, len - 2);
        s[len - 2] = '\0';
    }
}

 void
coding_sa_append_csv_token(char* dst, size_t cap, const char* tok)
{
    if (!dst || cap == 0 || !tok) {
        return;
    }
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s", tok);
    char* t = coding_sa_trim_inplace(tmp);
    coding_sa_strip_quotes_inplace(t);
    t = coding_sa_trim_inplace(t);
    if (!t[0]) {
        return;
    }
    size_t cur = strlen(dst);
    if (cur > 0 && cur + 1 < cap) {
        dst[cur++] = ',';
        dst[cur] = '\0';
    }
    if (cur < cap - 1) {
        snprintf(dst + cur, cap - cur, "%s", t);
    }
}

 bool
coding_sa_get_pico_home_sa(char* out, size_t cap)
{
    const char* env_home = getenv("PICO_AGENT_HOME");
    if (env_home && env_home[0]) {
        return snprintf(out, cap, "%s", env_home) < (int)cap;
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        return snprintf(out, cap, "%s/.pico-agent", home) < (int)cap;
    }
    return false;
}

 bool
coding_sa_is_valid_agent_name(const char* name)
{
    if (!name || !name[0]) {
        return false;
    }
    size_t len = strlen(name);
    if (len > 60) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!isalnum(c) && c != '-' && c != '_') {
            return false;
        }
    }
    return true;
}

void
coding_sa_make_task_preview(const char* task, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!task) {
        return;
    }
    size_t j = 0;
    bool   prev_sp = false;
    for (size_t i = 0; task[i] && j + 1 < cap; i++) {
        unsigned char c = (unsigned char)task[i];
        if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
            if (!prev_sp && j > 0) {
                out[j++] = ' ';
                prev_sp = true;
            }
        } else {
            out[j++] = (char)c;
            prev_sp = false;
        }
    }
    while (j > 0 && out[j - 1] == ' ') {
        j--;
    }
    out[j] = '\0';
}

void
coding_sa_slot_snapshot_info_locked(const subagent_slot_t* s, coding_subagent_info_t* out)
{
    memset(out, 0, sizeof(*out));
    snprintf(out->agent_id, sizeof(out->agent_id), "%s", s->agent_id);
    snprintf(out->role, sizeof(out->role), "%s", s->role);
    snprintf(out->nickname, sizeof(out->nickname), "%s", s->nickname);
    snprintf(out->parent_agent_id, sizeof(out->parent_agent_id), "%s", s->parent_agent_id);
    snprintf(out->task_preview, sizeof(out->task_preview), "%s", s->task_preview);
    snprintf(out->workspace_root, sizeof(out->workspace_root), "%s", s->workspace_root);
    out->sandbox_mode = s->sandbox_mode;
    snprintf(out->provider_id, sizeof(out->provider_id), "%s", s->provider_id);
    snprintf(out->model_name, sizeof(out->model_name), "%s", s->model_name);
    snprintf(out->reasoning_effort, sizeof(out->reasoning_effort), "%s", s->reasoning_effort);
    out->status = s->status;
    out->depth = s->depth;
    out->max_turns = s->max_turns;
    out->turns_completed = s->turns_completed;
    out->iterations_done = s->iterations_done;
    out->tool_calls_count = s->tool_calls_count;
    out->prompt_tokens = s->prompt_tokens;
    out->completion_tokens = s->completion_tokens;
    out->total_tokens = s->total_tokens;
    out->total_cost = s->total_cost;
    snprintf(out->current_tool, sizeof(out->current_tool), "%s", s->current_tool);
    snprintf(out->error, sizeof(out->error), "%s", s->error);
    out->downgraded = s->downgraded;
    out->auto_routed_role = s->auto_routed_role;
    snprintf(out->worktree_path, sizeof(out->worktree_path), "%s", s->worktree_path);
    snprintf(out->worktree_diff_stat, sizeof(out->worktree_diff_stat), "%s", s->worktree_diff_stat);
    out->started_at = s->started_at;
    out->updated_at = s->updated_at;
    out->finished_at = s->finished_at;
}

void
coding_sa_slot_append_log_locked(subagent_slot_t* s, const char* line)
{
    if (!s || !line || !line[0]) {
        return;
    }
    if (!s->log_buf) {
        s->log_buf = (char*)calloc(1, SA_LOG_CAP);
        if (!s->log_buf) {
            return;
        }
        s->log_len = 0;
    }
    size_t llen = strlen(line);
    bool   need_nl = (line[llen - 1] != '\n');
    size_t add = llen + (need_nl ? 1 : 0);
    if (add >= SA_LOG_CAP - 1) {
        line += (add - (SA_LOG_CAP - 1));
        llen = strlen(line);
        need_nl = (llen > 0 && line[llen - 1] != '\n');
        add = llen + (need_nl ? 1 : 0);
        if (add >= SA_LOG_CAP) {
            add = SA_LOG_CAP - 1;
        }
        s->log_len = 0;
    } else if (s->log_len + add >= SA_LOG_CAP) {
        size_t drop = (s->log_len + add) - (SA_LOG_CAP - 1);
        if (drop >= s->log_len) {
            s->log_len = 0;
        } else {
            memmove(s->log_buf, s->log_buf + drop, s->log_len - drop);
            s->log_len -= drop;
        }
    }
    if (llen > 0 && s->log_len + llen < SA_LOG_CAP) {
        memcpy(s->log_buf + s->log_len, line, llen);
        s->log_len += llen;
    }
    if (need_nl && s->log_len + 1 < SA_LOG_CAP) {
        s->log_buf[s->log_len++] = '\n';
    }
    s->log_buf[s->log_len] = '\0';
}

void
coding_sa_slot_free_contents_locked(subagent_slot_t* s,
                                    char*            out_rm_base,
                                    size_t           base_cap,
                                    char*            out_rm_wt,
                                    size_t           wt_cap)
{
    if (out_rm_base && base_cap > 0) {
        out_rm_base[0] = '\0';
    }
    if (out_rm_wt && wt_cap > 0) {
        out_rm_wt[0] = '\0';
    }
    if (s->is_worktree && s->worktree_path[0] && s->base_workspace_root[0]) {
        if (out_rm_base && base_cap > 0) {
            snprintf(out_rm_base, base_cap, "%s", s->base_workspace_root);
        }
        if (out_rm_wt && wt_cap > 0) {
            snprintf(out_rm_wt, wt_cap, "%s", s->worktree_path);
        }
    }
    for (size_t i = 0; i < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        free(s->extra_writable_dirs[i]);
        s->extra_writable_dirs[i] = NULL;
    }
    s->extra_writable_dir_count = 0;
    if (s->history) {
        csilk_json_free(s->history);
        s->history = NULL;
    }
    free(s->last_summary);
    s->last_summary = NULL;
    free(s->log_buf);
    s->log_buf = NULL;
    s->log_len = 0;
    memset(s, 0, sizeof(*s));
}

int
coding_sa_find_slot_by_id_locked(const char* agent_id)
{
    if (!agent_id || !agent_id[0]) {
        return -1;
    }
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (g_coding_sa_slots[i].used && strcmp(g_coding_sa_slots[i].agent_id, agent_id) == 0) {
            return i;
        }
    }
    return -1;
}

void
coding_sa_join_slot_thread_unlocked(int idx, unsigned expected_gen)
{
    pthread_mutex_lock(&g_coding_sa_lock);
    if (g_coding_sa_slots[idx].used && g_coding_sa_slots[idx].generation == expected_gen &&
        g_coding_sa_slots[idx].has_thread) {
        pthread_t th = g_coding_sa_slots[idx].thread;
        g_coding_sa_slots[idx].has_thread = false;
        pthread_mutex_unlock(&g_coding_sa_lock);
        pthread_join(th, NULL);
        pthread_mutex_lock(&g_coding_sa_lock);
    }
    while (g_coding_sa_slots[idx].used && g_coding_sa_slots[idx].generation == expected_gen &&
           g_coding_sa_slots[idx].active_exec_count > 0) {
        pthread_cond_wait(&g_coding_sa_cond, &g_coding_sa_lock);
    }
    pthread_mutex_unlock(&g_coding_sa_lock);
}

 int
coding_sa_mkdir_p_local(const char* dir)
{
    if (!dir || !dir[0]) {
        return -1;
    }
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", dir) >= (int)sizeof(tmp)) {
        return -1;
    }
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

void
coding_sa_make_abs_deadline(struct timespec* ts, int timeout_ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += timeout_ms / 1000;
    ts->tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

/* -------------------------------------------------------------------------- */
/* Public Lifecycle APIs                                                      */
/* -------------------------------------------------------------------------- */
