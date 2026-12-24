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
static unsigned                    s_next_seq = 1;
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

const char*
coding_subagent_status_to_string(coding_subagent_status_t st)
{
    switch (st) {
        case CODING_SUBAGENT_RUNNING:   return "running";
        case CODING_SUBAGENT_COMPLETED: return "completed";
        case CODING_SUBAGENT_FAILED:    return "failed";
        case CODING_SUBAGENT_CANCELLED: return "cancelled";
        default:                        return "unknown";
    }
}

const char*
coding_subagent_auto_mode_to_string(coding_subagent_auto_mode_t mode)
{
    switch (mode) {
        case CODING_SUBAGENT_AUTO_OFF:        return "off";
        case CODING_SUBAGENT_AUTO_AGGRESSIVE: return "aggressive";
        case CODING_SUBAGENT_AUTO_BALANCED:
        default:                              return "auto";
    }
}

coding_subagent_auto_mode_t
coding_subagent_auto_mode_from_string(const char* s)
{
    if (!s || !s[0]) {
        return CODING_SUBAGENT_AUTO_BALANCED;
    }
    if (strcasecmp(s, "off") == 0 || strcasecmp(s, "manual") == 0 ||
        strcasecmp(s, "false") == 0 || strcmp(s, "0") == 0) {
        return CODING_SUBAGENT_AUTO_OFF;
    }
    if (strcasecmp(s, "aggressive") == 0 || strcasecmp(s, "eager") == 0) {
        return CODING_SUBAGENT_AUTO_AGGRESSIVE;
    }
    return CODING_SUBAGENT_AUTO_BALANCED;
}

bool
coding_subagent_auto_mode_is_valid(const char* s)
{
    if (!s || !s[0]) {
        return false;
    }
    return strcasecmp(s, "off") == 0 || strcasecmp(s, "manual") == 0 ||
           strcasecmp(s, "false") == 0 || strcmp(s, "0") == 0 ||
           strcasecmp(s, "auto") == 0 || strcasecmp(s, "balanced") == 0 ||
           strcasecmp(s, "on") == 0 || strcasecmp(s, "true") == 0 ||
           strcmp(s, "1") == 0 || strcasecmp(s, "aggressive") == 0 ||
           strcasecmp(s, "eager") == 0;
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

const char*
coding_subagent_strategy_to_string(coding_subagent_strategy_t st)
{
    switch (st) {
        case CODING_SUBAGENT_STRATEGY_DELEGATE_SYNC:  return "delegate_task";
        case CODING_SUBAGENT_STRATEGY_SPAWN_PARALLEL: return "spawn_parallel";
        case CODING_SUBAGENT_STRATEGY_DIRECT:
        default:                                      return "direct";
    }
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
coding_sa_slot_free_contents_locked(subagent_slot_t* s)
{
    if (s->is_worktree && s->worktree_path[0] && s->base_workspace_root[0]) {
        coding_sa_remove_worktree(s->base_workspace_root, s->worktree_path);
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
    if (!g_coding_sa_slots[idx].used || g_coding_sa_slots[idx].generation != expected_gen || !g_coding_sa_slots[idx].has_thread) {
        pthread_mutex_unlock(&g_coding_sa_lock);
        return;
    }
    pthread_t th = g_coding_sa_slots[idx].thread;
    g_coding_sa_slots[idx].has_thread = false;
    pthread_mutex_unlock(&g_coding_sa_lock);
    pthread_join(th, NULL);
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

static bool
resolve_subagent_cwd(const char* base_ws, const char* req_cwd, char* out_ws, size_t out_cap)
{
    if (!base_ws || !base_ws[0]) {
        return false;
    }
    char base_real[PATH_MAX];
    if (!realpath(base_ws, base_real)) {
        snprintf(out_ws, out_cap, "%s", base_ws);
        return (!req_cwd || !req_cwd[0]);
    }
    if (!req_cwd || !req_cwd[0] || strcmp(req_cwd, ".") == 0) {
        return snprintf(out_ws, out_cap, "%s", base_real) < (int)out_cap;
    }
    if (req_cwd[0] == '/') {
        return false;
    }
    char cand[PATH_MAX];
    if (snprintf(cand, sizeof(cand), "%s/%s", base_real, req_cwd) >= (int)sizeof(cand)) {
        return false;
    }
    char cand_real[PATH_MAX];
    if (!realpath(cand, cand_real)) {
        return false;
    }
    struct stat st;
    if (stat(cand_real, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }
    size_t blen = strlen(base_real);
    if (strncmp(cand_real, base_real, blen) != 0 ||
        (cand_real[blen] != '\0' && cand_real[blen] != '/')) {
        return false;
    }
    return snprintf(out_ws, out_cap, "%s", cand_real) < (int)out_cap;
}

static bool
should_evict_slot_locked(int idx)
{
    const subagent_slot_t* s = &g_coding_sa_slots[idx];
    if (!s->used) {
        return true;
    }
    return (s->status != CODING_SUBAGENT_RUNNING);
}

static int
alloc_slot_locked(int* out_evict_idx, unsigned* out_evict_gen)
{
    *out_evict_idx = -1;
    *out_evict_gen = 0;
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (!g_coding_sa_slots[i].used) {
            return i;
        }
    }
    /* Evict oldest non-running slot */
    int     best = -1;
    int64_t best_ts = 0;
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (should_evict_slot_locked(i)) {
            int64_t ts = g_coding_sa_slots[i].finished_at > 0 ? g_coding_sa_slots[i].finished_at : g_coding_sa_slots[i].updated_at;
            if (best < 0 || ts < best_ts) {
                best = i;
                best_ts = ts;
            }
        }
    }
    if (best >= 0) {
        if (g_coding_sa_slots[best].has_thread) {
            *out_evict_idx = best;
            *out_evict_gen = g_coding_sa_slots[best].generation;
        }
        return best;
    }
    return -1;
}

int
coding_subagent_spawn(const coding_subagent_spawn_opts_t* opts,
                      coding_subagent_info_t*             out_info,
                      char**                              out_summary,
                      char*                               err_buf,
                      size_t                              err_cap)
{
    if (out_summary) {
        *out_summary = NULL;
    }
    if (!opts || !opts->task || !opts->task[0]) {
        coding_sa_set_err(err_buf, err_cap, "task is required");
        return -1;
    }

    int cur_max_conc = CODING_SUBAGENT_DEFAULT_MAX_CONCURRENT;
    int cur_max_depth = CODING_SUBAGENT_DEFAULT_MAX_DEPTH;
    int cur_def_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    coding_subagent_get_limits(&cur_max_conc, &cur_max_depth, &cur_def_turns);

    int eff_max_depth =
        (opts->max_depth_override > 0) ? opts->max_depth_override : cur_max_depth;
    if (eff_max_depth < 1) {
        eff_max_depth = 1;
    }
    if (eff_max_depth > 3) {
        eff_max_depth = 3;
    }
    if (opts->parent_depth >= eff_max_depth) {
        char msg[128];
        snprintf(msg,
                 sizeof(msg),
                 "subagent_depth_limit: nested subagent calls are disabled (max depth %d)",
                 eff_max_depth);
        coding_sa_set_err(err_buf, err_cap, msg);
        return -1;
    }

    bool        role_omitted = (!opts->role || !opts->role[0]);
    bool        role_auto = (!role_omitted && strcasecmp(opts->role, "auto") == 0);
    char        inferred_role[64] = {0};
    bool        auto_routed = false;
    const char* req_role = role_omitted ? "default" : opts->role;
    if (role_auto || (role_omitted && coding_subagent_get_auto_mode() != CODING_SUBAGENT_AUTO_OFF)) {
        if (coding_subagent_infer_role(opts->workspace_root,
                                       opts->task,
                                       opts->parent_sandbox,
                                       opts->parent_approval,
                                       inferred_role,
                                       sizeof(inferred_role))) {
            req_role = inferred_role;
            auto_routed = true;
        } else if (role_auto) {
            req_role = "default";
        }
    }
    coding_subagent_def_t def;
    bool                  found_def =
        coding_subagent_find_def(opts->workspace_root, req_role, &def);
    if (!found_def) {
        coding_subagent_find_def(opts->workspace_root, "default", &def);
    }

    char eff_ws[PATH_MAX] = {0};
    if (opts->workspace_root && opts->workspace_root[0]) {
        if (!resolve_subagent_cwd(opts->workspace_root, opts->cwd, eff_ws, sizeof(eff_ws))) {
            coding_sa_set_err(err_buf,
                    err_cap,
                    "invalid cwd: must be an existing directory inside workspace_root");
            return -1;
        }
    }

    bool ws_restricted =
        (opts->workspace_root && opts->workspace_root[0])
            ? pico_coding_config_is_workspace_restricted(opts->workspace_root)
            : false;

    bool              wants_write = false;
    ai_sandbox_mode_t sub_sb = AI_SANDBOX_READ_ONLY;
    bool              downgraded = false;

    if (opts->mode && opts->mode[0]) {
        wants_write = (strcasecmp(opts->mode, "workspace-write") == 0);
    } else if (strcasecmp(req_role, "explorer") == 0 || strcasecmp(req_role, "reviewer") == 0) {
        wants_write = false;
    } else if (found_def && def.has_mode) {
        wants_write = (def.mode == AI_SANDBOX_WORKSPACE_WRITE ||
                       def.mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    } else if (strcasecmp(req_role, "worker") == 0) {
        wants_write = true;
    }

    if (wants_write) {
        if (found_def && strcmp(def.source, "workspace") == 0 && ws_restricted) {
            downgraded = true;
        } else if (opts->parent_sandbox != AI_SANDBOX_READ_ONLY &&
                   opts->parent_approval == AI_APPROVAL_NEVER) {
            sub_sb = AI_SANDBOX_WORKSPACE_WRITE;
        } else {
            downgraded = true;
        }
    }

    int max_turns = opts->max_turns;
    if (max_turns <= 0) {
        max_turns = (found_def && def.max_turns > 0) ? def.max_turns : cur_def_turns;
    }
    if (max_turns < 1) {
        max_turns = 1;
    }
    if (max_turns > 30) {
        max_turns = 30;
    }

    const char* eff_model = NULL;
    if (opts->model_name && opts->model_name[0]) {
        eff_model = opts->model_name;
    } else if (found_def && def.model[0]) {
        eff_model = def.model;
    } else if (opts->parent_model_name && opts->parent_model_name[0]) {
        eff_model = opts->parent_model_name;
    }

    const char* eff_effort = NULL;
    if (opts->reasoning_effort && opts->reasoning_effort[0] &&
        strcmp(opts->reasoning_effort, "auto") != 0) {
        eff_effort = opts->reasoning_effort;
    } else if (found_def && def.reasoning_effort[0] &&
               strcmp(def.reasoning_effort, "auto") != 0) {
        eff_effort = def.reasoning_effort;
    }

    /* Allocate slot under lock, enforcing max_concurrent */
    int      evict_idx = -1;
    unsigned evict_gen = 0;
    int      slot_idx = -1;
    unsigned gen = 0;
    coding_subagent_info_t spawned_info;

    pthread_mutex_lock(&g_coding_sa_lock);
    int running_count = 0;
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (g_coding_sa_slots[i].used && g_coding_sa_slots[i].status == CODING_SUBAGENT_RUNNING) {
            running_count++;
        }
    }
    if (running_count >= cur_max_conc) {
        pthread_mutex_unlock(&g_coding_sa_lock);
        char msg[128];
        snprintf(msg,
                 sizeof(msg),
                 "subagent_concurrency_limit: %d/%d subagents currently running",
                 running_count,
                 cur_max_conc);
        coding_sa_set_err(err_buf, err_cap, msg);
        return -1;
    }
    slot_idx = alloc_slot_locked(&evict_idx, &evict_gen);
    if (slot_idx < 0) {
        pthread_mutex_unlock(&g_coding_sa_lock);
        coding_sa_set_err(err_buf, err_cap, "subagent_concurrency_limit: all slots occupied");
        return -1;
    }
    if (evict_idx >= 0) {
        pthread_t th = g_coding_sa_slots[evict_idx].thread;
        g_coding_sa_slots[evict_idx].has_thread = false;
        pthread_mutex_unlock(&g_coding_sa_lock);
        pthread_join(th, NULL);
        pthread_mutex_lock(&g_coding_sa_lock);
    }

    subagent_slot_t* s = &g_coding_sa_slots[slot_idx];
    if (s->used) {
        coding_sa_slot_free_contents_locked(s);
    }
    s->used = true;
    s->generation = g_coding_sa_next_gen++;
    gen = s->generation;
    atomic_init(&s->cancel_flag, false);
    s->cancel_requested = false;
    snprintf(s->agent_id, sizeof(s->agent_id), "sa_%u", s_next_seq++);
    snprintf(s->role, sizeof(s->role), "%s", found_def ? def.name : req_role);
    snprintf(s->nickname,
             sizeof(s->nickname),
             "%s",
             (opts->nickname && opts->nickname[0]) ? opts->nickname : "");
    snprintf(s->parent_agent_id,
             sizeof(s->parent_agent_id),
             "%s",
             opts->parent_agent_id ? opts->parent_agent_id : "");
    coding_sa_make_task_preview(opts->task, s->task_preview, sizeof(s->task_preview));
    snprintf(s->workspace_root, sizeof(s->workspace_root), "%s", eff_ws);
    snprintf(s->base_workspace_root,
             sizeof(s->base_workspace_root),
             "%s",
             opts->workspace_root ? opts->workspace_root : "");
    if (opts->use_worktree && sub_sb != AI_SANDBOX_READ_ONLY && opts->workspace_root &&
        opts->workspace_root[0]) {
        char wt_dir[PATH_MAX] = {0};
        if (coding_sa_create_worktree(opts->workspace_root, wt_dir, sizeof(wt_dir))) {
            s->is_worktree = true;
            snprintf(s->worktree_path, sizeof(s->worktree_path), "%s", wt_dir);
            snprintf(s->workspace_root, sizeof(s->workspace_root), "%s", wt_dir);
        }
    }
    for (size_t i = 0;
         i < opts->extra_writable_dir_count && i < AI_MAX_EXTRA_WRITABLE_DIRS;
         i++) {
        if (opts->extra_writable_dirs && opts->extra_writable_dirs[i] &&
            opts->extra_writable_dirs[i][0]) {
            char* dup = strdup(opts->extra_writable_dirs[i]);
            if (dup) {
                s->extra_writable_dirs[s->extra_writable_dir_count++] = dup;
            }
        }
    }
    s->sandbox_mode = sub_sb;
    s->approval_policy = AI_APPROVAL_NEVER;
    snprintf(s->provider_id,
             sizeof(s->provider_id),
             "%s",
             opts->provider_id ? opts->provider_id : "");
    snprintf(s->model_name, sizeof(s->model_name), "%s", eff_model ? eff_model : "");
    snprintf(s->reasoning_effort,
             sizeof(s->reasoning_effort),
             "%s",
             eff_effort ? eff_effort : "");
    if (opts->tools_override && opts->tools_override[0]) {
        snprintf(s->allowed_tools, sizeof(s->allowed_tools), "%s", opts->tools_override);
    } else if (found_def && def.tools[0]) {
        snprintf(s->allowed_tools, sizeof(s->allowed_tools), "%s", def.tools);
    }
    if (found_def && def.disallowed_tools[0]) {
        snprintf(s->disallowed_tools, sizeof(s->disallowed_tools), "%s", def.disallowed_tools);
    }
static const char* k_subagent_fast_discipline =
    "\n\n[SUBAGENT TOOL DISCIPLINE]\n"
    "- Prefer `file_outline` and `search_files` (`output_mode: \"files_with_matches\"` or `\"count\"`) before reading large files; batch parallel ranged `read_file` (`ranges`) calls instead of sequential paging.\n"
    "- When multiple checks are needed, batch them in `run_checks` (`output_mode: \"compact\"`); when edits are allowed, pair `apply_patch` with inline `verify` when practical.\n"
    "- Return concise, factual text-only findings with concrete `file:line` references; skip preamble, task restatement, empty sections, and raw file/log walls.\n";

    const char* base_sp = def.system_prompt[0]
                              ? def.system_prompt
                              : "Focused delegated sub-task (return a concise, factual report with concrete file paths and line numbers):";
    size_t disc_len = strlen(k_subagent_fast_discipline);
    size_t max_base = (sizeof(s->system_prompt) > disc_len + 1)
                          ? (sizeof(s->system_prompt) - disc_len - 1)
                          : 0;
    size_t base_len = strlen(base_sp);
    if (base_len > max_base) {
        base_len = max_base;
    }
    memcpy(s->system_prompt, base_sp, base_len);
    memcpy(s->system_prompt + base_len, k_subagent_fast_discipline, disc_len);
    s->system_prompt[base_len + disc_len] = '\0';
    s->enable_web_search = opts->enable_web_search;
    s->downgraded = downgraded;
    s->auto_routed_role = auto_routed;
    s->user_id = opts->user_id;
    s->depth = opts->parent_depth + 1;
    s->max_depth = eff_max_depth;
    s->max_turns = max_turns;
    s->status = CODING_SUBAGENT_RUNNING;
    s->started_at = coding_sa_now_unix();
    s->updated_at = s->started_at;

    s->history = csilk_json_array();
    if (s->system_prompt[0]) {
        csilk_json_t* smsg = csilk_json_object();
        csilk_json_add_string(smsg, "role", "system");
        csilk_json_add_string(smsg, "content", s->system_prompt);
        csilk_json_array_append(s->history, smsg);
    }
    if (opts->fork_context && opts->parent_messages && csilk_json_is_array(opts->parent_messages)) {
        size_t total = csilk_json_array_size(opts->parent_messages);
        size_t start = (total > SA_MAX_FORK_MSGS) ? (total - SA_MAX_FORK_MSGS) : 0;
        for (size_t i = start; i < total; i++) {
            const csilk_json_t* m = csilk_json_array_get(opts->parent_messages, i);
            if (!m || !csilk_json_is_object(m)) {
                continue;
            }
            const char* role = csilk_json_get_string(m, "role");
            const char* content = csilk_json_get_string(m, "content");
            if (!role || !content || !content[0]) {
                continue;
            }
            if (strcmp(role, "user") != 0 && strcmp(role, "assistant") != 0) {
                continue;
            }
            csilk_json_t* copy_m = csilk_json_object();
            csilk_json_add_string(copy_m, "role", role);
            csilk_json_add_string(copy_m, "content", content);
            csilk_json_array_append(s->history, copy_m);
        }
    }

    csilk_json_t* umsg = csilk_json_object();
    csilk_json_add_string(umsg, "role", "user");
    csilk_json_add_string(umsg, "content", opts->task);
    csilk_json_array_append(s->history, umsg);

    coding_sa_slot_snapshot_info_locked(s, &spawned_info);
    pthread_mutex_unlock(&g_coding_sa_lock);

    coding_sa_emit_event("spawned", &spawned_info, spawned_info.task_preview);

    if (!opts->background) {
        if (opts->sync_cancel_token) {
            subagent_sync_thread_arg_t sarg = {
                .slot_idx = slot_idx,
                .gen = gen,
                .sync_cancel_token = opts->sync_cancel_token,
                .sync_tool_call_id = opts->sync_tool_call_id,
                .sync_on_output_chunk = opts->sync_on_output_chunk,
                .sync_on_file_diff = opts->sync_on_file_diff,
                .sync_cb_udata = opts->sync_cb_udata,
                .done = false,
            };
            pthread_t sync_thr;
            if (pthread_create(&sync_thr, NULL, coding_sa_sync_worker_thread, &sarg) == 0) {
                bool cancel_propagated = false;
                pthread_mutex_lock(&g_coding_sa_lock);
                while (!sarg.done) {
                    if (!cancel_propagated && *opts->sync_cancel_token) {
                        cancel_propagated = true;
                        if (g_coding_sa_slots[slot_idx].used && g_coding_sa_slots[slot_idx].generation == gen) {
                            atomic_store(&g_coding_sa_slots[slot_idx].cancel_flag, true);
                            g_coding_sa_slots[slot_idx].cancel_requested = true;
                        }
                        pthread_cond_broadcast(&g_coding_sa_cond);
                    }
                    struct timespec slice;
                    coding_sa_make_wait_slice(&slice, NULL, 25L);
                    (void)pthread_cond_timedwait(&g_coding_sa_cond, &g_coding_sa_lock, &slice);
                }
                pthread_mutex_unlock(&g_coding_sa_lock);
                pthread_join(sync_thr, NULL);
            } else {
                coding_sa_run_turn(slot_idx,
                                  gen,
                                  true,
                                  opts->sync_cancel_token,
                                  opts->sync_tool_call_id,
                                  opts->sync_on_output_chunk,
                                  opts->sync_on_file_diff,
                                  opts->sync_cb_udata);
            }
        } else {
            coding_sa_run_turn(slot_idx,
                              gen,
                              true,
                              opts->sync_cancel_token,
                              opts->sync_tool_call_id,
                              opts->sync_on_output_chunk,
                              opts->sync_on_file_diff,
                              opts->sync_cb_udata);
        }
        pthread_mutex_lock(&g_coding_sa_lock);
        s = &g_coding_sa_slots[slot_idx];
        if (s->used && s->generation == gen) {
            if (out_info) {
                coding_sa_slot_snapshot_info_locked(s, out_info);
            }
            if (out_summary) {
                *out_summary = strdup(s->last_summary ? s->last_summary : "");
            }
            if (s->status != CODING_SUBAGENT_COMPLETED && err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s", s->error[0] ? s->error : "subagent failed");
            }
        }
        pthread_mutex_unlock(&g_coding_sa_lock);
        return 0;
    }

    subagent_thread_arg_t* targ = (subagent_thread_arg_t*)calloc(1, sizeof(*targ));
    if (!targ) {
        pthread_mutex_lock(&g_coding_sa_lock);
        if (g_coding_sa_slots[slot_idx].used && g_coding_sa_slots[slot_idx].generation == gen) {
            coding_sa_slot_free_contents_locked(&g_coding_sa_slots[slot_idx]);
        }
        pthread_mutex_unlock(&g_coding_sa_lock);
        coding_sa_set_err(err_buf, err_cap, "out of memory");
        return -1;
    }
    targ->slot_idx = slot_idx;
    targ->generation = gen;

    pthread_t th;
    if (pthread_create(&th, NULL, coding_sa_worker_thread, targ) != 0) {
        free(targ);
        pthread_mutex_lock(&g_coding_sa_lock);
        if (g_coding_sa_slots[slot_idx].used && g_coding_sa_slots[slot_idx].generation == gen) {
            coding_sa_slot_free_contents_locked(&g_coding_sa_slots[slot_idx]);
        }
        pthread_mutex_unlock(&g_coding_sa_lock);
        coding_sa_set_err(err_buf, err_cap, "failed to create subagent worker thread");
        return -1;
    }

    pthread_mutex_lock(&g_coding_sa_lock);
    if (g_coding_sa_slots[slot_idx].used && g_coding_sa_slots[slot_idx].generation == gen) {
        g_coding_sa_slots[slot_idx].thread = th;
        g_coding_sa_slots[slot_idx].has_thread = true;
        if (out_info) {
            coding_sa_slot_snapshot_info_locked(&g_coding_sa_slots[slot_idx], out_info);
        }
    } else {
        pthread_mutex_unlock(&g_coding_sa_lock);
        pthread_join(th, NULL);
        coding_sa_set_err(err_buf, err_cap, "subagent slot closed during startup");
        return -1;
    }
    pthread_mutex_unlock(&g_coding_sa_lock);
    return 0;
}
