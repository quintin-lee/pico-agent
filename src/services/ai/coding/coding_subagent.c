#include "services/ai/coding/coding_subagent.h"

#include "cli/coding_config.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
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

#define SA_LOG_CAP        (32 * 1024)
#define SA_STEER_CAP      4096
#define SA_MAX_FORK_MSGS  12
#define SA_DEFAULT_WAIT_MS 120000
#define SA_MAX_WAIT_MS     300000
#define SA_MIN_WAIT_MS     100

typedef struct {
    bool                     used;
    bool                     has_thread;
    bool                     thread_exited;
    bool                     closing;
    pthread_t                thread;
    atomic_bool              cancel_flag;
    volatile bool            cancel_requested;
    char                     agent_id[32];
    char                     role[64];
    char                     parent_agent_id[32];
    char                     task_preview[256];
    char                     workspace_root[PATH_MAX];
    char                     base_workspace_root[PATH_MAX];
    char*                    extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t                   extra_writable_dir_count;
    ai_sandbox_mode_t        sandbox_mode;
    ai_approval_policy_t     approval_policy;
    char                     provider_id[64];
    char                     model_name[128];
    char                     reasoning_effort[16];
    char                     allowed_tools[512];
    char                     disallowed_tools[512];
    char                     system_prompt[4096];
    bool                     enable_web_search;
    bool                     downgraded;
    bool                     auto_routed_role;
    bool                     is_worktree;
    char                     worktree_path[PATH_MAX];
    char                     worktree_diff_stat[512];
    int64_t                  user_id;
    int                      depth;
    int                      max_depth;
    int                      max_turns;
    coding_subagent_status_t status;
    int                      turns_completed;
    int                      iterations_done;
    int                      tool_calls_count;
    int                      prompt_tokens;
    int                      completion_tokens;
    int                      total_tokens;
    double                   total_cost;
    char                     current_tool[64];
    char                     error[256];
    int64_t                  started_at;
    int64_t                  updated_at;
    int64_t                  finished_at;
    csilk_json_t*            history;
    char*                    last_summary;
    char*                    log_buf;
    size_t                   log_len;
    char                     pending_steer[SA_STEER_CAP];
    bool                     has_pending_steer;
    unsigned                 generation;
} subagent_slot_t;

typedef struct {
    int      slot_idx;
    unsigned generation;
} subagent_thread_arg_t;

typedef struct {
    int                  slot_idx;
    unsigned             generation;
    bool                 is_sync;
    const volatile bool* sync_cancel_token;
    const char*          sync_tool_call_id;
    void (*sync_on_output_chunk)(const char* call_id,
                                 const char* stream,
                                 const char* chunk,
                                 void*       udata);
    void (*sync_on_file_diff)(const char* call_id,
                              const char* path,
                              const char* diff_text,
                              void*       udata);
    void* sync_cb_udata;
} subagent_cb_ctx_t;

static pthread_mutex_t          s_sub_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t           s_sub_cond = PTHREAD_COND_INITIALIZER;
static subagent_slot_t          s_slots[CODING_SUBAGENT_MAX_SLOTS];
static unsigned                 s_next_seq = 1;
static unsigned                 s_next_gen = 1;
static int                         s_max_concurrent = CODING_SUBAGENT_DEFAULT_MAX_CONCURRENT;
static int                         s_max_depth = CODING_SUBAGENT_DEFAULT_MAX_DEPTH;
static int                         s_default_max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
static coding_subagent_auto_mode_t s_auto_mode = CODING_SUBAGENT_AUTO_BALANCED;

static pthread_mutex_t          s_ev_lock = PTHREAD_MUTEX_INITIALIZER;
static coding_subagent_event_cb s_ev_cb = NULL;
static void*                    s_ev_udata = NULL;

static void
set_err(char* buf, size_t cap, const char* msg)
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
    pthread_mutex_lock(&s_sub_lock);
    if (mode == CODING_SUBAGENT_AUTO_OFF || mode == CODING_SUBAGENT_AUTO_BALANCED ||
        mode == CODING_SUBAGENT_AUTO_AGGRESSIVE) {
        s_auto_mode = mode;
    }
    pthread_mutex_unlock(&s_sub_lock);
}

coding_subagent_auto_mode_t
coding_subagent_get_auto_mode(void)
{
    pthread_mutex_lock(&s_sub_lock);
    coding_subagent_auto_mode_t m = s_auto_mode;
    pthread_mutex_unlock(&s_sub_lock);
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

static void
emit_event(const char* event_type, const coding_subagent_info_t* info, const char* detail)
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
    pthread_mutex_lock(&s_sub_lock);
    if (max_concurrent == 0) {
        s_max_concurrent = CODING_SUBAGENT_DEFAULT_MAX_CONCURRENT;
    } else if (max_concurrent >= 1 && max_concurrent <= 8) {
        s_max_concurrent = max_concurrent;
    }
    if (max_depth == 0) {
        s_max_depth = CODING_SUBAGENT_DEFAULT_MAX_DEPTH;
    } else if (max_depth >= 1 && max_depth <= 3) {
        s_max_depth = max_depth;
    }
    if (default_max_turns == 0) {
        s_default_max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    } else if (default_max_turns >= 1 && default_max_turns <= 30) {
        s_default_max_turns = default_max_turns;
    }
    pthread_mutex_unlock(&s_sub_lock);
}

void
coding_subagent_get_limits(int* out_max_concurrent,
                           int* out_max_depth,
                           int* out_default_max_turns)
{
    pthread_mutex_lock(&s_sub_lock);
    if (out_max_concurrent) {
        *out_max_concurrent = s_max_concurrent;
    }
    if (out_max_depth) {
        *out_max_depth = s_max_depth;
    }
    if (out_default_max_turns) {
        *out_default_max_turns = s_default_max_turns;
    }
    pthread_mutex_unlock(&s_sub_lock);
}

/* -------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* -------------------------------------------------------------------------- */

static int64_t
now_unix(void)
{
    return (int64_t)time(NULL);
}

static char*
trim_inplace(char* s)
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

static void
strip_quotes_inplace(char* s)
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

static void
append_csv_token(char* dst, size_t cap, const char* tok)
{
    if (!dst || cap == 0 || !tok) {
        return;
    }
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s", tok);
    char* t = trim_inplace(tmp);
    strip_quotes_inplace(t);
    t = trim_inplace(t);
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

static bool
get_pico_home_sa(char* out, size_t cap)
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

static bool
is_valid_agent_name(const char* name)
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

static void
make_task_preview(const char* task, char* out, size_t cap)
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

static void
slot_snapshot_info_locked(const subagent_slot_t* s, coding_subagent_info_t* out)
{
    memset(out, 0, sizeof(*out));
    snprintf(out->agent_id, sizeof(out->agent_id), "%s", s->agent_id);
    snprintf(out->role, sizeof(out->role), "%s", s->role);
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

static void
slot_append_log_locked(subagent_slot_t* s, const char* line)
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

static int
sa_git_exec(const char* ws, char* const argv[], char* out_buf, size_t out_cap)
{
    if (out_buf && out_cap > 0) {
        out_buf[0] = '\0';
    }
    int pfd[2] = {-1, -1};
    if (out_buf && out_cap > 0 && pipe(pfd) != 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (pfd[0] >= 0) {
            close(pfd[0]);
            close(pfd[1]);
        }
        return -1;
    }
    if (pid == 0) {
        if (pfd[0] >= 0) {
            close(pfd[0]);
            dup2(pfd[1], STDOUT_FILENO);
            close(pfd[1]);
        } else {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) {
                dup2(dn, STDOUT_FILENO);
                if (dn > STDERR_FILENO) {
                    close(dn);
                }
            }
        }
        int de = open("/dev/null", O_WRONLY);
        if (de >= 0) {
            dup2(de, STDERR_FILENO);
            if (de > STDERR_FILENO) {
                close(de);
            }
        }
        setenv("GIT_TERMINAL_PROMPT", "0", 1);
        if (ws && ws[0] && chdir(ws) != 0) {
            _exit(126);
        }
        execvp("git", argv);
        _exit(127);
    }
    if (pfd[1] >= 0) {
        close(pfd[1]);
    }
    if (pfd[0] >= 0 && out_buf && out_cap > 1) {
        size_t pos = 0;
        while (pos + 1 < out_cap) {
            ssize_t n = read(pfd[0], out_buf + pos, out_cap - 1 - pos);
            if (n > 0) {
                pos += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        out_buf[pos] = '\0';
        close(pfd[0]);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) {
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static bool
sa_create_worktree(const char* base_ws, char* out_wt_path, size_t cap)
{
    if (!base_ws || !base_ws[0] || !out_wt_path || cap == 0) {
        return false;
    }
    char chk[32] = {0};
    char* const chk_argv[] = {(char*)"git", (char*)"rev-parse", (char*)"--is-inside-work-tree", NULL};
    if (sa_git_exec(base_ws, chk_argv, chk, sizeof(chk)) != 0 || strncmp(chk, "true", 4) != 0) {
        return false;
    }
    char tmpl[] = "/tmp/pico-agent-wt-XXXXXX";
    char* dir = mkdtemp(tmpl);
    if (!dir) {
        return false;
    }
    /* Remove empty placeholder dir so git worktree add can create it cleanly */
    rmdir(dir);
    char* const add_argv[] = {
        (char*)"git", (char*)"worktree", (char*)"add", (char*)"--detach", dir, (char*)"HEAD", NULL};
    if (sa_git_exec(base_ws, add_argv, NULL, 0) != 0) {
        return false;
    }
    snprintf(out_wt_path, cap, "%s", dir);
    return true;
}

static void
sa_remove_worktree(const char* base_ws, const char* wt_path)
{
    if (!base_ws || !base_ws[0] || !wt_path || !wt_path[0]) {
        return;
    }
    char* const rm_argv[] = {
        (char*)"git", (char*)"worktree", (char*)"remove", (char*)"--force", (char*)wt_path, NULL};
    (void)sa_git_exec(base_ws, rm_argv, NULL, 0);
}

static void
slot_free_contents_locked(subagent_slot_t* s)
{
    if (s->is_worktree && s->worktree_path[0] && s->base_workspace_root[0]) {
        sa_remove_worktree(s->base_workspace_root, s->worktree_path);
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

static int
find_slot_by_id_locked(const char* agent_id)
{
    if (!agent_id || !agent_id[0]) {
        return -1;
    }
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (s_slots[i].used && strcmp(s_slots[i].agent_id, agent_id) == 0) {
            return i;
        }
    }
    return -1;
}

static void
join_slot_thread_unlocked(int idx, unsigned expected_gen)
{
    pthread_mutex_lock(&s_sub_lock);
    if (!s_slots[idx].used || s_slots[idx].generation != expected_gen || !s_slots[idx].has_thread) {
        pthread_mutex_unlock(&s_sub_lock);
        return;
    }
    pthread_t th = s_slots[idx].thread;
    s_slots[idx].has_thread = false;
    pthread_mutex_unlock(&s_sub_lock);
    pthread_join(th, NULL);
}

static int
mkdir_p_local(const char* dir)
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

static void
make_abs_deadline(struct timespec* ts, int timeout_ms)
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
/* Built-in & Custom Agent Definition Discovery                               */
/* -------------------------------------------------------------------------- */

static void
init_builtin_defs(coding_subagent_def_t* builtins, size_t* out_count)
{
    size_t n = 0;

    memset(&builtins[n], 0, sizeof(builtins[n]));
    snprintf(builtins[n].name, sizeof(builtins[n].name), "default");
    snprintf(builtins[n].description,
             sizeof(builtins[n].description),
             "General focused sub-task agent (read-only by default, explicit workspace-write supported)");
    snprintf(builtins[n].when_to_use,
             sizeof(builtins[n].when_to_use),
             "Focused self-contained sub-tasks that do not match a narrower specialist role.");
    builtins[n].auto_invoke = true;
    builtins[n].mode = AI_SANDBOX_READ_ONLY;
    builtins[n].has_mode = true;
    builtins[n].max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    snprintf(builtins[n].system_prompt,
             sizeof(builtins[n].system_prompt),
             "Focused delegated sub-task (return a concise, factual report with concrete file paths and line numbers):");
    snprintf(builtins[n].source, sizeof(builtins[n].source), "builtin");
    n++;

    memset(&builtins[n], 0, sizeof(builtins[n]));
    snprintf(builtins[n].name, sizeof(builtins[n].name), "explorer");
    snprintf(builtins[n].description,
             sizeof(builtins[n].description),
             "Fast read-only codebase researcher mapping files, symbols, and call paths");
    snprintf(builtins[n].when_to_use,
             sizeof(builtins[n].when_to_use),
             "Broad codebase exploration, architecture mapping, tracing call chains across modules, or investigating unfamiliar areas without polluting main context.");
    snprintf(builtins[n].triggers,
             sizeof(builtins[n].triggers),
             "architecture,codebase,how does,trace,call chain,call path,walk through,map out,overview,explore,survey,find all,across the repo,across the codebase,where is,investigate,root cause,diagnose,架构,源码,调用链,梳理,排查,定位,分析项目,项目结构,全仓库,跨模块,工作原理,根因");
    builtins[n].auto_invoke = true;
    builtins[n].mode = AI_SANDBOX_READ_ONLY;
    builtins[n].has_mode = true;
    builtins[n].max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    snprintf(builtins[n].tools,
             sizeof(builtins[n].tools),
             "read_file,list_dir,find_files,search_files,file_outline,view_image,list_mcp_resources,read_mcp_resource");
    snprintf(builtins[n].system_prompt,
             sizeof(builtins[n].system_prompt),
             "Explorer subagent (read-only): quickly map relevant files, symbols, call paths, and concrete line numbers. Do not edit files.");
    snprintf(builtins[n].source, sizeof(builtins[n].source), "builtin");
    n++;

    memset(&builtins[n], 0, sizeof(builtins[n]));
    snprintf(builtins[n].name, sizeof(builtins[n].name), "reviewer");
    snprintf(builtins[n].description,
             sizeof(builtins[n].description),
             "Read-only code and diff reviewer checking bugs, security risks, and regressions");
    snprintf(builtins[n].when_to_use,
             sizeof(builtins[n].when_to_use),
             "Code review, PR/diff inspection, security audit, bug hunting, memory/concurrency checks, or independent post-edit regression review.");
    snprintf(builtins[n].triggers,
             sizeof(builtins[n].triggers),
             "code review,review,audit,security,vulnerability,regression,inspect diff,git diff,pull request,check bugs,find bugs,memory leak,race condition,deadlock,edge case,代码审查,审查,审计,安全检查,安全漏洞,漏洞,内存泄漏,死锁,竞态,回归,检视,复核,隐患");
    builtins[n].auto_invoke = true;
    builtins[n].mode = AI_SANDBOX_READ_ONLY;
    builtins[n].has_mode = true;
    builtins[n].max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    snprintf(builtins[n].tools,
             sizeof(builtins[n].tools),
             "read_file,list_dir,find_files,search_files,file_outline,shell_exec,run_checks,list_mcp_resources,read_mcp_resource");
    snprintf(builtins[n].system_prompt,
             sizeof(builtins[n].system_prompt),
             "Reviewer subagent (read-only): inspect code and diff for bugs, security risks, edge cases, and regressions. Report findings ordered by severity with file:line references.");
    snprintf(builtins[n].source, sizeof(builtins[n].source), "builtin");
    n++;

    memset(&builtins[n], 0, sizeof(builtins[n]));
    snprintf(builtins[n].name, sizeof(builtins[n].name), "worker");
    snprintf(builtins[n].description,
             sizeof(builtins[n].description),
             "Bounded implementation agent that edits files and runs verification checks");
    snprintf(builtins[n].when_to_use,
             sizeof(builtins[n].when_to_use),
             "Bounded multi-file implementation, refactoring, migration, or parallel test writing (requires parent sandbox != read-only and approval_policy == never).");
    snprintf(builtins[n].triggers,
             sizeof(builtins[n].triggers),
             "refactor,migrate,batch edit,parallel fix,parallel implement,multi-file,add unit tests,write tests,重构,迁移,批量修改,并行实现,并行修复,补充测试");
    builtins[n].auto_invoke = true;
    builtins[n].mode = AI_SANDBOX_WORKSPACE_WRITE;
    builtins[n].has_mode = true;
    builtins[n].max_turns = 12;
    snprintf(builtins[n].system_prompt,
             sizeof(builtins[n].system_prompt),
             "Worker subagent: complete the bounded implementation task cleanly, verify relevant checks, and report exact changed files and results.");
    snprintf(builtins[n].source, sizeof(builtins[n].source), "builtin");
    n++;

    *out_count = n;
}

static bool
def_exists(const coding_subagent_def_t* arr, size_t count, const char* name)
{
    for (size_t i = 0; i < count; i++) {
        if (strcasecmp(arr[i].name, name) == 0) {
            return true;
        }
    }
    return false;
}

static bool
parse_agent_def_file(const char*            path,
                     const char*            source,
                     bool                   workspace_restricted,
                     coding_subagent_def_t* out)
{
    FILE* f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 65536) {
        fclose(f);
        return false;
    }
    size_t sz = (size_t)st.st_size;
    char*  buf = (char*)malloc(sz + 1);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t rd = fread(buf, 1, sz, f);
    fclose(f);
    buf[rd] = '\0';

    memset(out, 0, sizeof(*out));
    snprintf(out->source, sizeof(out->source), "%s", source);
    snprintf(out->path, sizeof(out->path), "%s", path);
    out->mode = AI_SANDBOX_READ_ONLY;
    out->has_mode = false;
    out->auto_invoke = true;
    out->max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;

    /* Default name from filename stem */
    const char* base = strrchr(path, '/');
    base = base ? base + 1 : path;
    snprintf(out->name, sizeof(out->name), "%.63s", base);
    char* dot = strrchr(out->name, '.');
    if (dot && strcasecmp(dot, ".md") == 0) {
        *dot = '\0';
    }

    const char* body = buf;
    if (strncmp(buf, "---\n", 4) == 0 || strncmp(buf, "---\r\n", 5) == 0) {
        const char* fm_start = (buf[3] == '\r') ? buf + 5 : buf + 4;
        const char* p = fm_start;
        const char* fm_end = NULL;
        while (*p) {
            if ((strncmp(p, "---\n", 4) == 0 || strncmp(p, "---\r\n", 5) == 0 ||
                 strcmp(p, "---") == 0) &&
                (p == fm_start || p[-1] == '\n')) {
                fm_end = p;
                break;
            }
            p++;
        }
        if (fm_end) {
            size_t fm_len = (size_t)(fm_end - fm_start);
            char*  fm = (char*)malloc(fm_len + 1);
            if (fm) {
                memcpy(fm, fm_start, fm_len);
                fm[fm_len] = '\0';
                char* saveptr = NULL;
                int   active_list = 0; /* 1=tools, 2=disallowed_tools, 3=triggers */
                for (char* line = strtok_r(fm, "\n", &saveptr);
                     line;
                     line = strtok_r(NULL, "\n", &saveptr)) {
                    size_t ll = strlen(line);
                    if (ll > 0 && line[ll - 1] == '\r') {
                        line[ll - 1] = '\0';
                    }
                    char* tr = trim_inplace(line);
                    if (!tr[0] || tr[0] == '#') {
                        continue;
                    }
                    if (active_list > 0 && tr[0] == '-' && (tr[1] == ' ' || tr[1] == '\t')) {
                        char* item = trim_inplace(tr + 1);
                        if (active_list == 1) {
                            append_csv_token(out->tools, sizeof(out->tools), item);
                        } else if (active_list == 2) {
                            append_csv_token(
                                out->disallowed_tools, sizeof(out->disallowed_tools), item);
                        } else if (active_list == 3) {
                            append_csv_token(out->triggers, sizeof(out->triggers), item);
                        }
                        continue;
                    }
                    active_list = 0;
                    char* colon = strchr(tr, ':');
                    if (!colon) {
                        continue;
                    }
                    *colon = '\0';
                    char* key = trim_inplace(tr);
                    char* val = trim_inplace(colon + 1);
                    strip_quotes_inplace(val);
                    if (strcasecmp(key, "name") == 0 && val[0]) {
                        snprintf(out->name, sizeof(out->name), "%s", val);
                    } else if (strcasecmp(key, "description") == 0) {
                        snprintf(out->description, sizeof(out->description), "%s", val);
                    } else if (strcasecmp(key, "when_to_use") == 0 ||
                               strcasecmp(key, "when-to-use") == 0) {
                        snprintf(out->when_to_use, sizeof(out->when_to_use), "%s", val);
                    } else if (strcasecmp(key, "auto_invoke") == 0 ||
                               strcasecmp(key, "auto-invoke") == 0 ||
                               strcasecmp(key, "auto_delegate") == 0 ||
                               strcasecmp(key, "auto-delegate") == 0) {
                        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 ||
                            strcasecmp(val, "no") == 0 || strcasecmp(val, "off") == 0) {
                            out->auto_invoke = false;
                        } else {
                            out->auto_invoke = true;
                        }
                    } else if (strcasecmp(key, "triggers") == 0) {
                        if (!val[0]) {
                            active_list = 3;
                        } else {
                            char* tcopy = strdup(val);
                            if (tcopy) {
                                char* sp2 = NULL;
                                for (char* tok = strtok_r(tcopy, ",", &sp2);
                                     tok;
                                     tok = strtok_r(NULL, ",", &sp2)) {
                                    append_csv_token(out->triggers, sizeof(out->triggers), tok);
                                }
                                free(tcopy);
                            }
                        }
                    } else if (strcasecmp(key, "mode") == 0 && val[0]) {
                        out->mode = ai_sandbox_mode_from_string(val);
                        out->has_mode = true;
                    } else if (strcasecmp(key, "model") == 0 && val[0]) {
                        snprintf(out->model, sizeof(out->model), "%s", val);
                    } else if ((strcasecmp(key, "reasoning_effort") == 0 ||
                                strcasecmp(key, "effort") == 0) &&
                               val[0]) {
                        snprintf(out->reasoning_effort, sizeof(out->reasoning_effort), "%s", val);
                    } else if (strcasecmp(key, "max_turns") == 0 && val[0]) {
                        int mt = atoi(val);
                        if (mt >= 1 && mt <= 30) {
                            out->max_turns = mt;
                        }
                    } else if (strcasecmp(key, "tools") == 0) {
                        if (!val[0]) {
                            active_list = 1;
                        } else {
                            char* tcopy = strdup(val);
                            if (tcopy) {
                                char* sp2 = NULL;
                                for (char* tok = strtok_r(tcopy, ",", &sp2);
                                     tok;
                                     tok = strtok_r(NULL, ",", &sp2)) {
                                    append_csv_token(out->tools, sizeof(out->tools), tok);
                                }
                                free(tcopy);
                            }
                        }
                    } else if (strcasecmp(key, "disallowed_tools") == 0 ||
                               strcasecmp(key, "disallowed-tools") == 0) {
                        if (!val[0]) {
                            active_list = 2;
                        } else {
                            char* tcopy = strdup(val);
                            if (tcopy) {
                                char* sp2 = NULL;
                                for (char* tok = strtok_r(tcopy, ",", &sp2);
                                     tok;
                                     tok = strtok_r(NULL, ",", &sp2)) {
                                    append_csv_token(out->disallowed_tools,
                                                     sizeof(out->disallowed_tools),
                                                     tok);
                                }
                                free(tcopy);
                            }
                        }
                    }
                }
                free(fm);
            }
            body = fm_end + 3;
            if (*body == '\r') {
                body++;
            }
            if (*body == '\n') {
                body++;
            }
        }
    }

    while (*body == '\n' || *body == '\r') {
        body++;
    }
    snprintf(out->system_prompt, sizeof(out->system_prompt), "%s", body);
    trim_inplace(out->system_prompt);
    if (!out->description[0]) {
        snprintf(out->description,
                 sizeof(out->description),
                 "Custom %s agent (%s)",
                 source,
                 ai_sandbox_mode_to_string(out->mode));
    }

    /* Security: untrusted workspace definitions cannot escalate to write mode */
    if (strcmp(source, "workspace") == 0 && workspace_restricted) {
        out->mode = AI_SANDBOX_READ_ONLY;
        out->has_mode = true;
    }

    free(buf);
    return is_valid_agent_name(out->name);
}

static void
json_array_or_str_to_csv(const csilk_json_t* node, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!node) {
        return;
    }
    if (csilk_json_is_string(node)) {
        const char* s = csilk_json_string_value(node);
        if (s) {
            snprintf(out, cap, "%s", s);
        }
        return;
    }
    if (csilk_json_is_array(node)) {
        size_t pos = 0;
        size_t n = csilk_json_array_size(node);
        for (size_t i = 0; i < n && pos + 2 < cap; i++) {
            const char* s = csilk_json_string_value(csilk_json_array_get(node, i));
            if (!s || !s[0]) {
                continue;
            }
            if (pos > 0) {
                out[pos++] = ',';
            }
            size_t take = strlen(s);
            if (take > cap - 1 - pos) {
                take = cap - 1 - pos;
            }
            memcpy(out + pos, s, take);
            pos += take;
            out[pos] = '\0';
        }
    }
}

static bool
parse_agent_toml_file(const char*            path,
                      const char*            source,
                      bool                   workspace_restricted,
                      coding_subagent_def_t* out)
{
    csilk_json_t* doc = pico_coding_toml_parse_file(path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return false;
    }
    memset(out, 0, sizeof(*out));
    snprintf(out->source, sizeof(out->source), "%s", source ? source : "workspace");
    snprintf(out->path, sizeof(out->path), "%s", path);
    out->auto_invoke = true;

    const char* name = csilk_json_get_string(doc, "name");
    if (name && name[0]) {
        snprintf(out->name, sizeof(out->name), "%s", name);
    } else {
        const char* base = strrchr(path, '/');
        base = base ? (base + 1) : path;
        size_t bl = strlen(base);
        if (bl > 5 && strcasecmp(base + bl - 5, ".toml") == 0) {
            bl -= 5;
        }
        if (bl >= sizeof(out->name)) {
            bl = sizeof(out->name) - 1;
        }
        memcpy(out->name, base, bl);
        out->name[bl] = '\0';
    }
    const char* desc = csilk_json_get_string(doc, "description");
    if (desc) {
        snprintf(out->description, sizeof(out->description), "%s", desc);
    }
    const char* wtu = csilk_json_get_string(doc, "when_to_use");
    if (wtu) {
        snprintf(out->when_to_use, sizeof(out->when_to_use), "%s", wtu);
    }
    json_array_or_str_to_csv(csilk_json_get(doc, "triggers"), out->triggers, sizeof(out->triggers));
    const csilk_json_t* ai_node = csilk_json_get(doc, "auto_invoke");
    if (ai_node && csilk_json_is_bool(ai_node)) {
        out->auto_invoke = csilk_json_bool_value(ai_node);
    }
    const char* sp = csilk_json_get_string(doc, "developer_instructions");
    if (!sp || !sp[0]) {
        sp = csilk_json_get_string(doc, "instructions");
    }
    if (!sp || !sp[0]) {
        sp = csilk_json_get_string(doc, "system_prompt");
    }
    if (sp && sp[0]) {
        snprintf(out->system_prompt, sizeof(out->system_prompt), "%s", sp);
    }
    const char* model = csilk_json_get_string(doc, "model");
    if (model && model[0]) {
        snprintf(out->model, sizeof(out->model), "%s", model);
    }
    const char* eff = csilk_json_get_string(doc, "model_reasoning_effort");
    if (!eff || !eff[0]) {
        eff = csilk_json_get_string(doc, "reasoning_effort");
    }
    if (eff && eff[0]) {
        snprintf(out->reasoning_effort, sizeof(out->reasoning_effort), "%s", eff);
    }
    const char* mode_s = csilk_json_get_string(doc, "sandbox_mode");
    if (!mode_s || !mode_s[0]) {
        mode_s = csilk_json_get_string(doc, "mode");
    }
    if (mode_s && mode_s[0]) {
        out->mode = ai_sandbox_mode_from_string(mode_s);
        out->has_mode = true;
    }
    const csilk_json_t* mt = csilk_json_get(doc, "max_turns");
    if (mt && csilk_json_is_number(mt)) {
        int v = (int)csilk_json_as_int64(mt, 0);
        if (v >= 1 && v <= 50) {
            out->max_turns = v;
        }
    }
    json_array_or_str_to_csv(csilk_json_get(doc, "tools"), out->tools, sizeof(out->tools));
    json_array_or_str_to_csv(
        csilk_json_get(doc, "disallowed_tools"), out->disallowed_tools, sizeof(out->disallowed_tools));

    if (workspace_restricted) {
        out->mode = AI_SANDBOX_READ_ONLY;
        out->has_mode = true;
    }
    csilk_json_free(doc);
    return is_valid_agent_name(out->name);
}

static void
scan_agents_dir(const char*            dir_path,
                const char*            source,
                bool                   workspace_restricted,
                coding_subagent_def_t* out,
                size_t*                count,
                size_t                 max_items)
{
    if (!dir_path || !dir_path[0] || *count >= max_items) {
        return;
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return;
    }
    char names[64][256];
    size_t nfiles = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL && nfiles < 64) {
        const char* fn = ent->d_name;
        if (!fn || fn[0] == '.') {
            continue;
        }
        size_t fl = strlen(fn);
        bool is_md = (fl >= 4 && strcasecmp(fn + fl - 3, ".md") == 0);
        bool is_toml = (fl >= 6 && strcasecmp(fn + fl - 5, ".toml") == 0);
        if (!is_md && !is_toml) {
            continue;
        }
        snprintf(names[nfiles++], sizeof(names[0]), "%s", fn);
    }
    closedir(d);

    for (size_t i = 0; i < nfiles; i++) {
        for (size_t j = i + 1; j < nfiles; j++) {
            if (strcmp(names[i], names[j]) > 0) {
                char tmp[256];
                memcpy(tmp, names[i], sizeof(tmp));
                memcpy(names[i], names[j], sizeof(names[j]));
                memcpy(names[j], tmp, sizeof(tmp));
            }
        }
    }

    for (size_t i = 0; i < nfiles && *count < max_items; i++) {
        char fp[PATH_MAX];
        if (snprintf(fp, sizeof(fp), "%s/%s", dir_path, names[i]) >= (int)sizeof(fp)) {
            continue;
        }
        size_t fl = strlen(names[i]);
        bool   is_toml = (fl >= 6 && strcasecmp(names[i] + fl - 5, ".toml") == 0);
        coding_subagent_def_t def;
        bool parsed = is_toml ? parse_agent_toml_file(fp, source, workspace_restricted, &def)
                              : parse_agent_def_file(fp, source, workspace_restricted, &def);
        if (parsed) {
            if (!def_exists(out, *count, def.name)) {
                out[(*count)++] = def;
            }
        }
    }
}

size_t
coding_subagent_discover_defs(const char*            workspace_root,
                              coding_subagent_def_t* out,
                              size_t                 max_items)
{
    if (!out || max_items == 0) {
        return 0;
    }
    size_t count = 0;
    bool   ws_restricted =
        (workspace_root && workspace_root[0])
            ? pico_coding_config_is_workspace_restricted(workspace_root)
            : false;

    if (workspace_root && workspace_root[0]) {
        static const char* const k_ws_dirs[] = {
            ".pico-agent/agents",
            ".agents/agents",
            ".codex/agents",
        };
        for (size_t i = 0; i < sizeof(k_ws_dirs) / sizeof(k_ws_dirs[0]); i++) {
            char dir[PATH_MAX];
            if (snprintf(dir, sizeof(dir), "%s/%s", workspace_root, k_ws_dirs[i]) <
                (int)sizeof(dir)) {
                scan_agents_dir(dir, "workspace", ws_restricted, out, &count, max_items);
            }
        }
    }

    char pico_home[PATH_MAX];
    if (get_pico_home_sa(pico_home, sizeof(pico_home))) {
        char dir[PATH_MAX];
        if (snprintf(dir, sizeof(dir), "%s/agents", pico_home) < (int)sizeof(dir)) {
            scan_agents_dir(dir, "user", false, out, &count, max_items);
        }
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        char dir[PATH_MAX];
        if (snprintf(dir, sizeof(dir), "%s/.agents/agents", home) < (int)sizeof(dir)) {
            scan_agents_dir(dir, "user", false, out, &count, max_items);
        }
    }

    coding_subagent_def_t builtins[8];
    size_t                bcount = 0;
    init_builtin_defs(builtins, &bcount);
    for (size_t i = 0; i < bcount && count < max_items; i++) {
        if (!def_exists(out, count, builtins[i].name)) {
            out[count++] = builtins[i];
        }
    }
    return count;
}

bool
coding_subagent_find_def(const char*            workspace_root,
                         const char*            name,
                         coding_subagent_def_t* out)
{
    if (!name || !name[0] || !out) {
        return false;
    }
    coding_subagent_def_t defs[32];
    size_t                n = coding_subagent_discover_defs(workspace_root, defs, 32);
    for (size_t i = 0; i < n; i++) {
        if (strcasecmp(defs[i].name, name) == 0) {
            *out = defs[i];
            return true;
        }
    }
    return false;
}

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} sa_strbuf_t;

static void
sa_sb_append_n(sa_strbuf_t* sb, const char* s, size_t n)
{
    if (!sb || !s || n == 0) {
        return;
    }
    if (sb->len + n + 1 > sb->cap) {
        size_t ncap = sb->cap == 0 ? 1024 : sb->cap * 2;
        while (ncap < sb->len + n + 1) {
            ncap *= 2;
        }
        char* nb = (char*)realloc(sb->data, ncap);
        if (!nb) {
            return;
        }
        sb->data = nb;
        sb->cap = ncap;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void
sa_sb_append(sa_strbuf_t* sb, const char* s)
{
    if (s) {
        sa_sb_append_n(sb, s, strlen(s));
    }
}

static void
sa_append_signal(char* dst, size_t cap, const char* tok)
{
    if (!dst || cap == 0 || !tok || !tok[0]) {
        return;
    }
    if (strstr(dst, tok) != NULL) {
        return;
    }
    size_t cur = strlen(dst);
    if (cur > 0 && cur + 2 < cap) {
        dst[cur++] = ',';
        dst[cur++] = ' ';
        dst[cur] = '\0';
    }
    if (cur < cap - 1) {
        snprintf(dst + cur, cap - cur, "%s", tok);
    }
}

static bool
contains_any_ci(const char* haystack, const char* const* needles, size_t count, const char** out_hit)
{
    if (!haystack || !haystack[0]) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (needles[i] && needles[i][0] && strcasestr(haystack, needles[i]) != NULL) {
            if (out_hit) {
                *out_hit = needles[i];
            }
            return true;
        }
    }
    return false;
}

static size_t
match_csv_triggers(const char* prompt,
                   const char* csv,
                   char*       first_match,
                   size_t      first_cap)
{
    if (first_match && first_cap > 0) {
        first_match[0] = '\0';
    }
    if (!prompt || !prompt[0] || !csv || !csv[0]) {
        return 0;
    }
    char* copy = strdup(csv);
    if (!copy) {
        return 0;
    }
    size_t hits = 0;
    char*  sp = NULL;
    for (char* tok = strtok_r(copy, ",", &sp); tok; tok = strtok_r(NULL, ",", &sp)) {
        char* t = trim_inplace(tok);
        if (strlen(t) < 2) {
            continue;
        }
        if (strcasestr(prompt, t) != NULL) {
            if (hits == 0 && first_match && first_cap > 0) {
                snprintf(first_match, first_cap, "%s", t);
            }
            hits++;
        }
    }
    free(copy);
    return hits;
}

static bool
prompt_has_opt_out(const char* prompt)
{
    static const char* const k_optout[] = {
        "don't use subagent",
        "do not use subagent",
        "no subagent",
        "without subagent",
        "do not delegate",
        "don't delegate",
        "no delegation",
        "不要用 subagent",
        "不用 subagent",
        "不要使用 subagent",
        "不要用子代理",
        "不用子代理",
        "不要使用子代理",
        "不要委派",
        "别用子代理",
    };
    return contains_any_ci(prompt, k_optout, sizeof(k_optout) / sizeof(k_optout[0]), NULL);
}

static bool
prompt_has_parallel_structure(const char* prompt)
{
    static const char* const k_par[] = {
        "in parallel",
        "simultaneously",
        "at the same time",
        "compare ",
        "both ",
        "multiple modules",
        "frontend and backend",
        "并行",
        "同时",
        "分别",
        "前后端",
        "对比",
        "多角度",
        "一方面",
        "另一方面",
        "逐个",
    };
    if (contains_any_ci(prompt, k_par, sizeof(k_par) / sizeof(k_par[0]), NULL)) {
        return true;
    }
    if (strstr(prompt, "1.") != NULL && strstr(prompt, "2.") != NULL) {
        return true;
    }
    if (strstr(prompt, "1、") != NULL && strstr(prompt, "2、") != NULL) {
        return true;
    }
    if (strstr(prompt, "①") != NULL && strstr(prompt, "②") != NULL) {
        return true;
    }
    int bullets = 0;
    const char* p = prompt;
    while (*p) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if ((*p == '-' || *p == '*') && p[1] == ' ') {
            bullets++;
            if (bullets >= 3) {
                return true;
            }
        }
        const char* nl = strchr(p, '\n');
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    return false;
}

static bool
prompt_has_broad_scope(const char* prompt)
{
    static const char* const k_broad[] = {
        "entire",
        "whole repo",
        "all files",
        "all modules",
        "across ",
        "multiple files",
        "codebase",
        "全仓库",
        "整个项目",
        "所有文件",
        "多个模块",
        "多个文件",
        "全链路",
        "跨模块",
    };
    return contains_any_ci(prompt, k_broad, sizeof(k_broad) / sizeof(k_broad[0]), NULL);
}

static bool
prompt_refs_prior_context(const char* prompt)
{
    static const char* const k_ref[] = {
        "above",
        "earlier",
        "previous",
        "based on that",
        "continue",
        "刚才",
        "上面",
        "前面",
        "基于上面",
        "继续",
    };
    return contains_any_ci(prompt, k_ref, sizeof(k_ref) / sizeof(k_ref[0]), NULL);
}

void
coding_subagent_route_task(const coding_subagent_route_input_t* in,
                           coding_subagent_route_t*             out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->strategy = CODING_SUBAGENT_STRATEGY_DIRECT;
    out->recommended_mode = AI_SANDBOX_READ_ONLY;
    snprintf(out->recommended_role, sizeof(out->recommended_role), "default");

    if (!in || !in->user_prompt || !in->user_prompt[0]) {
        snprintf(out->reason, sizeof(out->reason), "empty prompt");
        return;
    }
    bool write_capable = (in->parent_sandbox != AI_SANDBOX_READ_ONLY &&
                          in->parent_approval == AI_APPROVAL_NEVER);
    out->write_capable = write_capable;

    if (in->auto_mode == CODING_SUBAGENT_AUTO_OFF) {
        snprintf(out->reason, sizeof(out->reason), "auto_mode is off");
        return;
    }
    if (in->subagent_depth > 0) {
        snprintf(out->reason, sizeof(out->reason), "nested subagent depth > 0");
        return;
    }
    if (prompt_has_opt_out(in->user_prompt)) {
        snprintf(out->reason, sizeof(out->reason), "explicit opt-out in prompt");
        return;
    }

    const char* p = in->user_prompt;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    size_t trimmed_len = strlen(p);
    while (trimmed_len > 0 && isspace((unsigned char)p[trimmed_len - 1])) {
        trimmed_len--;
    }

    bool parallel_struct = prompt_has_parallel_structure(in->user_prompt);
    bool broad_scope = prompt_has_broad_scope(in->user_prompt);
    bool ctx_pressure =
        (in->context_window > 0 &&
         (in->estimated_context_tokens * 100) / (size_t)in->context_window >= 55) ||
        in->history_msg_count >= 14;

    coding_subagent_def_t defs[32];
    size_t                dn = coding_subagent_discover_defs(in->workspace_root, defs, 32);

    int  best_idx = -1;
    int  best_score = 0;
    bool best_custom_match = false;
    char best_sig[256] = {0};

    int second_idx = -1;
    int second_score = 0;

    int scores[32];
    memset(scores, 0, sizeof(scores));

    for (size_t i = 0; i < dn; i++) {
        const coding_subagent_def_t* d = &defs[i];
        if (!d->auto_invoke) {
            continue;
        }
        bool is_builtin = (strcmp(d->source, "builtin") == 0);
        int  sc = 0;
        bool custom_hit = false;
        char sig[256] = {0};
        char first_tok[96] = {0};

        if (!is_builtin) {
            size_t hits = match_csv_triggers(in->user_prompt, d->triggers, first_tok, sizeof(first_tok));
            if (hits > 0) {
                sc = 50 + (int)((hits - 1) * 15);
                if (sc > 95) {
                    sc = 95;
                }
                custom_hit = true;
                sa_append_signal(sig, sizeof(sig), first_tok);
            }
            char at_name[72];
            snprintf(at_name, sizeof(at_name), "@%s", d->name);
            if (strcasestr(in->user_prompt, at_name) != NULL ||
                (strlen(d->name) >= 4 && strcasestr(in->user_prompt, d->name) != NULL)) {
                sc += 45;
                if (sc > 98) {
                    sc = 98;
                }
                custom_hit = true;
                sa_append_signal(sig, sizeof(sig), d->name);
            }
            if (d->mode == AI_SANDBOX_WORKSPACE_WRITE && !write_capable && sc > 0) {
                sc -= 5;
                sa_append_signal(sig, sizeof(sig), "read_only_clamped");
            }
        } else if (strcmp(d->name, "explorer") == 0) {
            size_t hits = match_csv_triggers(in->user_prompt, d->triggers, first_tok, sizeof(first_tok));
            if (hits > 0) {
                sc = 35 + (int)((hits - 1) * 15);
                if (sc > 75) {
                    sc = 75;
                }
                sa_append_signal(sig, sizeof(sig), first_tok);
            }
            if (broad_scope) {
                sc += 20;
                sa_append_signal(sig, sizeof(sig), "broad_scope");
            }
            if (hits > 0 && trimmed_len >= 160) {
                sc += 10;
                sa_append_signal(sig, sizeof(sig), "complex_prompt");
            }
        } else if (strcmp(d->name, "reviewer") == 0) {
            size_t hits = match_csv_triggers(in->user_prompt, d->triggers, first_tok, sizeof(first_tok));
            if (hits > 0) {
                sc = 40 + (int)((hits - 1) * 15);
                if (sc > 80) {
                    sc = 80;
                }
                sa_append_signal(sig, sizeof(sig), first_tok);
                static const char* const k_rev_ctx[] = {
                    "diff", "commit", "pull request", "改动", "提交", "代码",
                };
                if (contains_any_ci(
                        in->user_prompt, k_rev_ctx, sizeof(k_rev_ctx) / sizeof(k_rev_ctx[0]), NULL)) {
                    sc += 15;
                    sa_append_signal(sig, sizeof(sig), "review_target");
                }
            }
        } else if (strcmp(d->name, "worker") == 0) {
            if (write_capable) {
                size_t hits =
                    match_csv_triggers(in->user_prompt, d->triggers, first_tok, sizeof(first_tok));
                if (hits > 0) {
                    sc = 30 + (int)((hits - 1) * 15);
                    if (sc > 70) {
                        sc = 70;
                    }
                    sa_append_signal(sig, sizeof(sig), first_tok);
                    if (broad_scope) {
                        sc += 20;
                        sa_append_signal(sig, sizeof(sig), "broad_scope");
                    }
                    if (parallel_struct) {
                        sc += 15;
                        sa_append_signal(sig, sizeof(sig), "parallel");
                    }
                }
            }
        }

        scores[i] = sc;
        if (sc > best_score) {
            second_idx = best_idx;
            second_score = best_score;
            best_idx = (int)i;
            best_score = sc;
            best_custom_match = custom_hit;
            snprintf(best_sig, sizeof(best_sig), "%s", sig);
        } else if (sc > second_score) {
            second_idx = (int)i;
            second_score = sc;
        }
    }

    if (best_idx >= 0 && best_score > 0 && ctx_pressure &&
        defs[best_idx].mode == AI_SANDBOX_READ_ONLY) {
        best_score += 15;
        sa_append_signal(best_sig, sizeof(best_sig), "context_pressure");
    }

    if (parallel_struct && best_score > 0) {
        sa_append_signal(best_sig, sizeof(best_sig), "parallel");
    }

    if (trimmed_len < 12 && !best_custom_match && best_score < 50) {
        snprintf(out->reason, sizeof(out->reason), "short prompt kept direct");
        return;
    }

    int threshold = (in->auto_mode == CODING_SUBAGENT_AUTO_AGGRESSIVE) ? 25 : 45;
    if (best_idx >= 0 && (best_score >= threshold || (parallel_struct && best_score >= 30))) {
        const coding_subagent_def_t* b = &defs[best_idx];
        out->should_delegate = true;
        out->confidence = best_score > 98 ? 98 : best_score;
        snprintf(out->recommended_role, sizeof(out->recommended_role), "%s", b->name);
        out->recommended_mode =
            (b->mode == AI_SANDBOX_WORKSPACE_WRITE && write_capable)
                ? AI_SANDBOX_WORKSPACE_WRITE
                : AI_SANDBOX_READ_ONLY;
        if (second_idx >= 0 && second_idx != best_idx && second_score >= 35 &&
            strcmp(defs[second_idx].name, "default") != 0 &&
            (strcmp(defs[second_idx].name, "worker") != 0 || write_capable)) {
            snprintf(out->secondary_role, sizeof(out->secondary_role), "%s", defs[second_idx].name);
        }
        out->strategy = (parallel_struct || out->secondary_role[0] != '\0')
                            ? CODING_SUBAGENT_STRATEGY_SPAWN_PARALLEL
                            : CODING_SUBAGENT_STRATEGY_DELEGATE_SYNC;
        out->fork_context =
            (in->history_msg_count >= 4 && prompt_refs_prior_context(in->user_prompt));
        snprintf(out->matched_signals, sizeof(out->matched_signals), "%s", best_sig);
        snprintf(out->reason,
                 sizeof(out->reason),
                 "matched role '%.48s'%s%.48s via [%.128s] (mode=%s, confidence=%d%%)",
                 out->recommended_role,
                 out->secondary_role[0] ? " + " : "",
                 out->secondary_role[0] ? out->secondary_role : "",
                 out->matched_signals[0] ? out->matched_signals : "heuristic",
                 ai_sandbox_mode_to_string(out->recommended_mode),
                 out->confidence);
    } else {
        snprintf(out->reason,
                 sizeof(out->reason),
                 "score %d below threshold %d; handle directly",
                 best_score,
                 threshold);
    }
}

bool
coding_subagent_infer_role(const char*          workspace_root,
                           const char*          task_text,
                           ai_sandbox_mode_t    parent_sandbox,
                           ai_approval_policy_t parent_approval,
                           char*                out_role,
                           size_t               role_cap)
{
    if (!out_role || role_cap == 0) {
        return false;
    }
    snprintf(out_role, role_cap, "default");
    if (!task_text || !task_text[0]) {
        return false;
    }
    coding_subagent_route_input_t rin = {
        .workspace_root = workspace_root,
        .user_prompt = task_text,
        .parent_sandbox = parent_sandbox,
        .parent_approval = parent_approval,
        .auto_mode = CODING_SUBAGENT_AUTO_AGGRESSIVE,
        .subagent_depth = 0,
    };
    coding_subagent_route_t route;
    coding_subagent_route_task(&rin, &route);
    if (route.should_delegate && route.confidence >= 30 && route.recommended_role[0] &&
        strcmp(route.recommended_role, "default") != 0) {
        snprintf(out_role, role_cap, "%s", route.recommended_role);
        return true;
    }
    return false;
}

char*
coding_subagent_build_l1_prompt_ex(const char*                 workspace_root,
                                   coding_subagent_auto_mode_t auto_mode,
                                   ai_sandbox_mode_t           parent_sandbox,
                                   ai_approval_policy_t        parent_approval)
{
    coding_subagent_def_t defs[32];
    size_t                n = coding_subagent_discover_defs(workspace_root, defs, 32);
    if (n == 0) {
        return NULL;
    }
    bool write_capable = (parent_sandbox != AI_SANDBOX_READ_ONLY &&
                          parent_approval == AI_APPROVAL_NEVER);

    sa_strbuf_t sb = {0};
    sa_sb_append(&sb,
                 "\n\n[AVAILABLE SUBAGENT ROLES]\n"
                 "Use `delegate_task` for bounded synchronous delegation, or `spawn_agent` / "
                 "`wait_agent` / `send_to_agent` / `list_agents` / `close_agent` for parallel "
                 "async multi-turn subagents:\n");

    char line[1024];
    for (size_t i = 0; i < n; i++) {
        snprintf(line,
                 sizeof(line),
                 "- `%.63s` (%.31s, %s%s): %.511s\n",
                 defs[i].name,
                 defs[i].source,
                 ai_sandbox_mode_to_string(defs[i].mode),
                 defs[i].auto_invoke ? "" : ", auto_invoke=false",
                 defs[i].description);
        sa_sb_append(&sb, line);
        if (defs[i].when_to_use[0]) {
            snprintf(line, sizeof(line), "  when_to_use: %s\n", defs[i].when_to_use);
            sa_sb_append(&sb, line);
        }
        if (strcmp(defs[i].source, "builtin") != 0 && defs[i].triggers[0]) {
            snprintf(line, sizeof(line), "  triggers: %s\n", defs[i].triggers);
            sa_sb_append(&sb, line);
        }
    }

    if (auto_mode == CODING_SUBAGENT_AUTO_OFF) {
        sa_sb_append(
            &sb,
            "\nAutomatic delegation is disabled (`subagents.auto_mode=off`). "
            "Only invoke subagents when explicitly requested by the user.\n");
        return sb.data;
    }

    sa_sb_append(&sb, "\n[AUTONOMOUS DELEGATION POLICY]\n");
    if (auto_mode == CODING_SUBAGENT_AUTO_AGGRESSIVE) {
        sa_sb_append(
            &sb,
            "- Aggressive mode is active: strongly prefer delegating non-trivial exploration, "
            "review, verification, or separable sub-tasks to specialist subagents right away "
            "to keep the main context focused.\n");
    }
    sa_sb_append(
        &sb,
        "- Proactively delegate without waiting for the user to ask when the task involves:\n"
        "  1. Broad codebase exploration, architecture mapping, or tracing call chains -> `explorer`.\n"
        "  2. Code/diff review, security/bug audit, or independent post-edit verification -> `reviewer`.\n"
        "  3. A task matching a custom role's `when_to_use` / `triggers`.\n"
        "  4. Two or more independent subtasks -> launch in parallel with `spawn_agent(..., background=true)` then collect via `wait_agent(wait_all=true)`.\n");
    if (write_capable) {
        sa_sb_append(
            &sb,
            "- Write subagents are ENABLED (`worker` with `workspace-write`) for bounded multi-file edits or parallel test writing.\n");
    } else {
        sa_sb_append(
            &sb,
            "- Write subagents are currently CLAMPED to `read-only` (requires workspace-write + approval never). Delegate research/review to subagents and apply edits directly in the main agent.\n");
    }
    sa_sb_append(
        &sb,
        "- Do NOT delegate trivial questions, greetings, or quick single-file reads/edits.\n"
        "- Omit `role` or pass `role=\"auto\"` to auto-infer the best specialist role from the task.\n"
        "- Close finished async subagents with `close_agent`, and synthesize concrete `file:line` findings.\n");
    return sb.data;
}

char*
coding_subagent_build_l1_prompt(const char* workspace_root)
{
    return coding_subagent_build_l1_prompt_ex(workspace_root,
                                              coding_subagent_get_auto_mode(),
                                              AI_SANDBOX_WORKSPACE_WRITE,
                                              AI_APPROVAL_ON_REQUEST);
}

char*
coding_subagent_build_routing_hint(const coding_subagent_route_input_t* in,
                                   const coding_subagent_route_t*       route)
{
    (void)in;
    if (!route || !route->should_delegate) {
        return NULL;
    }
    sa_strbuf_t sb = {0};
    char        line[512];
    sa_sb_append(&sb, "\n\n[SUBAGENT AUTO-ROUTING HINT]\n");
    if (route->secondary_role[0]) {
        snprintf(line,
                 sizeof(line),
                 "- recommended_strategy: %s\n"
                 "- recommended_role: %s (secondary: %s)\n"
                 "- recommended_sandbox: %s\n"
                 "- write_subagents: %s\n"
                 "- confidence: %d%%\n",
                 coding_subagent_strategy_to_string(route->strategy),
                 route->recommended_role,
                 route->secondary_role,
                 ai_sandbox_mode_to_string(route->recommended_mode),
                 route->write_capable ? "enabled" : "read-only clamped",
                 route->confidence);
    } else {
        snprintf(line,
                 sizeof(line),
                 "- recommended_strategy: %s\n"
                 "- recommended_role: %s\n"
                 "- recommended_sandbox: %s\n"
                 "- write_subagents: %s\n"
                 "- confidence: %d%%\n",
                 coding_subagent_strategy_to_string(route->strategy),
                 route->recommended_role,
                 ai_sandbox_mode_to_string(route->recommended_mode),
                 route->write_capable ? "enabled" : "read-only clamped",
                 route->confidence);
    }
    sa_sb_append(&sb, line);
    if (route->fork_context) {
        sa_sb_append(&sb, "- fork_context: true (recent parent conversation seems relevant)\n");
    }
    if (route->matched_signals[0]) {
        snprintf(line, sizeof(line), "- matched_signals: %s\n", route->matched_signals);
        sa_sb_append(&sb, line);
    }
    if (route->strategy == CODING_SUBAGENT_STRATEGY_SPAWN_PARALLEL) {
        sa_sb_append(
            &sb,
            "- action: Consider launching independent sub-tasks concurrently with `spawn_agent(..., background=true)`, collecting results via `wait_agent(wait_all=true)`, and closing them with `close_agent`. You retain final judgment if the task turns out trivial.\n");
    } else {
        snprintf(line,
                 sizeof(line),
                 "- action: Consider delegating via `delegate_task(role=\"%s\", mode=\"%s\", ...)` to keep main context clean. You retain final judgment if a quick direct lookup suffices.\n",
                 route->recommended_role,
                 ai_sandbox_mode_to_string(route->recommended_mode));
        sa_sb_append(&sb, line);
    }
    return sb.data;
}

int
coding_subagent_create_def_file_ex(const char*       workspace_root,
                                   bool              workspace_scope,
                                   const char*       name,
                                   const char*       description,
                                   const char*       when_to_use,
                                   const char*       triggers,
                                   ai_sandbox_mode_t mode,
                                   char*             out_path,
                                   size_t            path_cap,
                                   char*             err_buf,
                                   size_t            err_cap)
{
    if (!is_valid_agent_name(name)) {
        set_err(err_buf, err_cap, "invalid agent name (use alphanumeric, '-', '_')");
        return -1;
    }
    char dir[PATH_MAX];
    if (workspace_scope) {
        if (!workspace_root || !workspace_root[0]) {
            set_err(err_buf, err_cap, "workspace_root is required for --workspace");
            return -1;
        }
        if (snprintf(dir, sizeof(dir), "%s/.pico-agent/agents", workspace_root) >=
            (int)sizeof(dir)) {
            set_err(err_buf, err_cap, "path too long");
            return -1;
        }
    } else {
        char pico_home[PATH_MAX];
        if (!get_pico_home_sa(pico_home, sizeof(pico_home))) {
            set_err(err_buf, err_cap, "cannot resolve PICO_AGENT_HOME / HOME");
            return -1;
        }
        if (snprintf(dir, sizeof(dir), "%s/agents", pico_home) >= (int)sizeof(dir)) {
            set_err(err_buf, err_cap, "path too long");
            return -1;
        }
    }
    if (mkdir_p_local(dir) != 0) {
        set_err(err_buf, err_cap, "failed to create agents directory");
        return -1;
    }
    char fp[PATH_MAX];
    if (snprintf(fp, sizeof(fp), "%s/%s.md", dir, name) >= (int)sizeof(fp)) {
        set_err(err_buf, err_cap, "path too long");
        return -1;
    }
    if (access(fp, F_OK) == 0) {
        set_err(err_buf, err_cap, "agent definition file already exists");
        return -1;
    }
    FILE* f = fopen(fp, "wb");
    if (!f) {
        set_err(err_buf, err_cap, strerror(errno));
        return -1;
    }
    const char* desc = (description && description[0])
                           ? description
                           : "Custom bounded coding subagent";
    fprintf(f,
            "---\n"
            "name: %s\n"
            "description: %s\n"
            "mode: %s\n"
            "max_turns: 10\n"
            "auto_invoke: true\n",
            name,
            desc,
            ai_sandbox_mode_to_string(mode));
    if (when_to_use && when_to_use[0]) {
        fprintf(f, "when_to_use: %s\n", when_to_use);
    } else {
        fprintf(f, "# when_to_use: Describe when the main agent should automatically invoke this role\n");
    }
    if (triggers && triggers[0]) {
        fprintf(f, "triggers: %s\n", triggers);
    } else {
        fprintf(f, "# triggers: keyword1,keyword2\n");
    }
    fprintf(f,
            "tools: read_file,list_dir,find_files,search_files\n"
            "---\n\n"
            "Focus strictly on the delegated task and return a concise, factual report with file:line references.\n");
    fclose(f);
    if (out_path && path_cap > 0) {
        snprintf(out_path, path_cap, "%s", fp);
    }
    return 0;
}

int
coding_subagent_create_def_file(const char*       workspace_root,
                                bool              workspace_scope,
                                const char*       name,
                                const char*       description,
                                ai_sandbox_mode_t mode,
                                char*             out_path,
                                size_t            path_cap,
                                char*             err_buf,
                                size_t            err_cap)
{
    return coding_subagent_create_def_file_ex(workspace_root,
                                              workspace_scope,
                                              name,
                                              description,
                                              NULL,
                                              NULL,
                                              mode,
                                              out_path,
                                              path_cap,
                                              err_buf,
                                              err_cap);
}

/* -------------------------------------------------------------------------- */
/* Runtime Execution Callbacks                                                */
/* -------------------------------------------------------------------------- */

static void
sa_on_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    (void)id;
    subagent_cb_ctx_t*     bc = (subagent_cb_ctx_t*)udata;
    coding_subagent_info_t info;
    bool                   have_info = false;
    char                   detail[192] = {0};

    pthread_mutex_lock(&s_sub_lock);
    subagent_slot_t* s = &s_slots[bc->slot_idx];
    if (s->used && s->generation == bc->generation) {
        if (bc->is_sync && bc->sync_cancel_token && *bc->sync_cancel_token) {
            atomic_store(&s->cancel_flag, true);
            s->cancel_requested = true;
        }
        snprintf(s->current_tool, sizeof(s->current_tool), "%s", name ? name : "");
        s->updated_at = now_unix();
        char lbuf[256];
        snprintf(lbuf,
                 sizeof(lbuf),
                 "-> %s(%.140s)",
                 name ? name : "tool",
                 args_json ? args_json : "");
        slot_append_log_locked(s, lbuf);
        slot_snapshot_info_locked(s, &info);
        have_info = true;
    }
    pthread_mutex_unlock(&s_sub_lock);

    snprintf(detail, sizeof(detail), "%s", name ? name : "tool");
    if (have_info) {
        emit_event("tool_call", &info, detail);
    }
    if (bc->is_sync && bc->sync_on_output_chunk) {
        char msg[224];
        snprintf(msg,
                 sizeof(msg),
                 "[subagent %s/%s] -> %s\n",
                 have_info ? info.agent_id : "",
                 have_info ? info.role : "",
                 name ? name : "tool");
        bc->sync_on_output_chunk(
            bc->sync_tool_call_id, "stdout", msg, bc->sync_cb_udata);
    }
}

static void
sa_on_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    (void)id;
    subagent_cb_ctx_t*     bc = (subagent_cb_ctx_t*)udata;
    coding_subagent_info_t info;
    bool                   have_info = false;

    pthread_mutex_lock(&s_sub_lock);
    subagent_slot_t* s = &s_slots[bc->slot_idx];
    if (s->used && s->generation == bc->generation) {
        if (bc->is_sync && bc->sync_cancel_token && *bc->sync_cancel_token) {
            atomic_store(&s->cancel_flag, true);
            s->cancel_requested = true;
        }
        s->current_tool[0] = '\0';
        s->updated_at = now_unix();
        char lbuf[256];
        snprintf(lbuf,
                 sizeof(lbuf),
                 "<- %s (%zu B)",
                 name ? name : "tool",
                 result_json ? strlen(result_json) : 0);
        slot_append_log_locked(s, lbuf);
        slot_snapshot_info_locked(s, &info);
        have_info = true;
    }
    pthread_mutex_unlock(&s_sub_lock);

    if (have_info) {
        emit_event("tool_result", &info, name ? name : "tool");
    }
}

static bool
sa_on_steer_poll(char* out_msg, size_t cap, void* udata)
{
    subagent_cb_ctx_t* bc = (subagent_cb_ctx_t*)udata;
    if (!out_msg || cap == 0 || !bc) {
        return false;
    }
    bool got = false;
    pthread_mutex_lock(&s_sub_lock);
    subagent_slot_t* s = &s_slots[bc->slot_idx];
    if (s->used && s->generation == bc->generation) {
        if (bc->is_sync && bc->sync_cancel_token && *bc->sync_cancel_token) {
            atomic_store(&s->cancel_flag, true);
            s->cancel_requested = true;
        }
        if (s->has_pending_steer && s->pending_steer[0]) {
            snprintf(out_msg, cap, "%s", s->pending_steer);
            s->pending_steer[0] = '\0';
            s->has_pending_steer = false;
            s->updated_at = now_unix();
            char lbuf[256];
            snprintf(lbuf, sizeof(lbuf), "[steer] %.180s", out_msg);
            slot_append_log_locked(s, lbuf);
            got = true;
        }
    }
    pthread_mutex_unlock(&s_sub_lock);
    return got;
}

static void
sa_on_file_diff(const char* call_id, const char* path, const char* diff_text, void* udata)
{
    subagent_cb_ctx_t* bc = (subagent_cb_ctx_t*)udata;
    if (bc && bc->is_sync && bc->sync_on_file_diff) {
        bc->sync_on_file_diff(call_id, path, diff_text, bc->sync_cb_udata);
    }
}

/* -------------------------------------------------------------------------- */
/* Core Turn Execution (shared by sync and async workers)                     */
/* -------------------------------------------------------------------------- */

static bool
timespec_is_reached(const struct timespec* now, const struct timespec* deadline)
{
    return (now->tv_sec > deadline->tv_sec) ||
           (now->tv_sec == deadline->tv_sec && now->tv_nsec >= deadline->tv_nsec);
}

static void
make_wait_slice(struct timespec* slice, const struct timespec* deadline, long slice_ms)
{
    clock_gettime(CLOCK_REALTIME, slice);
    slice->tv_nsec += slice_ms * 1000000L;
    while (slice->tv_nsec >= 1000000000L) {
        slice->tv_sec += 1;
        slice->tv_nsec -= 1000000000L;
    }
    if (deadline && timespec_is_reached(slice, deadline)) {
        *slice = *deadline;
    }
}

static void
run_subagent_turn(int                  slot_idx,
                  unsigned             gen,
                  bool                 is_sync,
                  const volatile bool* sync_cancel_token,
                  const char*          sync_tool_call_id,
                  void (*sync_on_output_chunk)(const char*, const char*, const char*, void*),
                  void (*sync_on_file_diff)(const char*, const char*, const char*, void*),
                  void* sync_cb_udata)
{
    ai_runtime_context_t   sub;
    coding_subagent_info_t start_info;
    bool                   valid = false;
    volatile bool*         cancel_ptr = NULL;

    ai_runtime_context_init(&sub);

    pthread_mutex_lock(&s_sub_lock);
    subagent_slot_t* s = &s_slots[slot_idx];
    if (s->used && s->generation == gen && !s->closing) {
        valid = true;
        sub.user_id = s->user_id;
        sub.enable_coding_tools = true;
        sub.enable_web_search = s->enable_web_search;
        sub.subagent_depth = s->depth;
        sub.subagent_max_depth = s->max_depth;
        snprintf(sub.subagent_id, sizeof(sub.subagent_id), "%s", s->agent_id);
        snprintf(sub.workspace_root, sizeof(sub.workspace_root), "%s", s->workspace_root);
        for (size_t i = 0;
             i < s->extra_writable_dir_count && i < AI_MAX_EXTRA_WRITABLE_DIRS;
             i++) {
            if (s->extra_writable_dirs[i] && s->extra_writable_dirs[i][0]) {
                snprintf(sub.extra_writable_dirs[sub.extra_writable_dir_count++],
                         sizeof(sub.extra_writable_dirs[0]),
                         "%s",
                         s->extra_writable_dirs[i]);
            }
        }
        sub.sandbox_mode = s->sandbox_mode;
        sub.approval_policy = AI_APPROVAL_NEVER;
        sub.disable_stream = true;
        sub.limits.max_iterations = s->max_turns;
        sub.limits.tool_budget = s->max_turns * 4;
        if (s->provider_id[0]) {
            snprintf(sub.provider_id, sizeof(sub.provider_id), "%s", s->provider_id);
        }
        if (s->model_name[0]) {
            snprintf(sub.model_name, sizeof(sub.model_name), "%s", s->model_name);
        }
        if (s->reasoning_effort[0] && strcmp(s->reasoning_effort, "auto") != 0) {
            snprintf(sub.reasoning_effort, sizeof(sub.reasoning_effort), "%s", s->reasoning_effort);
        }
        snprintf(sub.allowed_tools, sizeof(sub.allowed_tools), "%s", s->allowed_tools);
        snprintf(sub.disallowed_tools, sizeof(sub.disallowed_tools), "%s", s->disallowed_tools);
        if (s->history) {
            csilk_json_free(sub.messages);
            sub.messages = csilk_json_copy(s->history);
        }
        /* Bind cancel_token to slot's persistent volatile bool flag (no atomic_bool cast). */
        cancel_ptr = &s->cancel_requested;
        sub.cancel_token = cancel_ptr;

        char tline[128];
        snprintf(tline, sizeof(tline), "[turn %d started] role=%s mode=%s",
                 s->turns_completed + 1,
                 s->role,
                 ai_sandbox_mode_to_string(s->sandbox_mode));
        slot_append_log_locked(s, tline);
        slot_snapshot_info_locked(s, &start_info);
    }
    pthread_mutex_unlock(&s_sub_lock);

    if (!valid) {
        ai_runtime_context_free(&sub);
        return;
    }

    if (is_sync && sync_cancel_token && *sync_cancel_token) {
        pthread_mutex_lock(&s_sub_lock);
        if (s_slots[slot_idx].used && s_slots[slot_idx].generation == gen) {
            atomic_store(&s_slots[slot_idx].cancel_flag, true);
            s_slots[slot_idx].cancel_requested = true;
        }
        pthread_mutex_unlock(&s_sub_lock);
    }

    emit_event("started", &start_info, start_info.role);

    subagent_cb_ctx_t cb_ctx = {
        .slot_idx = slot_idx,
        .generation = gen,
        .is_sync = is_sync,
        .sync_cancel_token = sync_cancel_token,
        .sync_tool_call_id = sync_tool_call_id,
        .sync_on_output_chunk = sync_on_output_chunk,
        .sync_on_file_diff = sync_on_file_diff,
        .sync_cb_udata = sync_cb_udata,
    };
    ai_runtime_callbacks_t cbs = {
        .on_tool_call = sa_on_tool_call,
        .on_tool_result = sa_on_tool_result,
        .on_file_diff = sa_on_file_diff,
        .on_steer_poll = sa_on_steer_poll,
    };

    ai_runtime_result_t res = ai_runtime_execute_with_callbacks(NULL, &sub, &cbs, &cb_ctx, NULL);

    coding_subagent_info_t end_info;
    bool                   emit_end = false;
    const char*            end_ev = "completed";

    pthread_mutex_lock(&s_sub_lock);
    s = &s_slots[slot_idx];
    if (s->used && s->generation == gen) {
        if (s->is_worktree && s->worktree_path[0]) {
            char st_buf[256] = {0};
            char df_buf[256] = {0};
            char* const st_argv[] = {(char*)"git", (char*)"status", (char*)"--short", NULL};
            char* const df_argv[] = {(char*)"git", (char*)"diff", (char*)"--stat", NULL};
            (void)sa_git_exec(s->worktree_path, st_argv, st_buf, sizeof(st_buf));
            (void)sa_git_exec(s->worktree_path, df_argv, df_buf, sizeof(df_buf));
            if (df_buf[0] || st_buf[0]) {
                snprintf(s->worktree_diff_stat,
                         sizeof(s->worktree_diff_stat),
                         "%s",
                         df_buf[0] ? df_buf : st_buf);
            } else {
                s->worktree_diff_stat[0] = '\0';
            }
        }
        bool was_cancelled =
            atomic_load(&s->cancel_flag) ||
            (is_sync && sync_cancel_token && *sync_cancel_token) ||
            (res.status.code == AI_RUNTIME_ERR_CANCELLED);
        s->current_tool[0] = '\0';
        s->turns_completed += 1;
        s->iterations_done += res.stats.iterations_done;
        s->tool_calls_count += res.stats.tool_calls_count;
        s->prompt_tokens += res.stats.prompt_tokens;
        s->completion_tokens += res.stats.completion_tokens;
        s->total_tokens += res.stats.total_tokens;
        s->total_cost += res.stats.total_cost;
        s->updated_at = now_unix();
        s->finished_at = s->updated_at;

        if (was_cancelled) {
            s->status = CODING_SUBAGENT_CANCELLED;
            snprintf(s->error, sizeof(s->error), "cancelled");
            end_ev = "cancelled";
        } else if (res.status.code == AI_RUNTIME_ERR_OK) {
            s->status = CODING_SUBAGENT_COMPLETED;
            s->error[0] = '\0';
            end_ev = "completed";
        } else {
            s->status = CODING_SUBAGENT_FAILED;
            const char* emsg =
                res.status.detail[0]
                    ? res.status.detail
                    : (res.status.message[0] ? res.status.message : "subagent failed");
            snprintf(s->error, sizeof(s->error), "%.255s", emsg);
            end_ev = "failed";
        }

        if (res.final_content && res.final_content[0]) {
            free(s->last_summary);
            s->last_summary = strdup(res.final_content);
            if (s->history && res.status.code == AI_RUNTIME_ERR_OK) {
                csilk_json_t* amsg = csilk_json_object();
                csilk_json_add_string(amsg, "role", "assistant");
                csilk_json_add_string(amsg, "content", res.final_content);
                csilk_json_array_append(s->history, amsg);
            }
        } else if (res.status.code == AI_RUNTIME_ERR_OK) {
            free(s->last_summary);
            s->last_summary = strdup("");
        }

        char lbuf[320];
        if (s->status == CODING_SUBAGENT_COMPLETED) {
            snprintf(lbuf,
                     sizeof(lbuf),
                     "[turn %d completed] iters=%d tools=%d tokens=%d",
                     s->turns_completed,
                     res.stats.iterations_done,
                     res.stats.tool_calls_count,
                     res.stats.total_tokens);
        } else {
            snprintf(lbuf,
                     sizeof(lbuf),
                     "[turn %d %s] %.200s",
                     s->turns_completed,
                     coding_subagent_status_to_string(s->status),
                     s->error);
        }
        slot_append_log_locked(s, lbuf);
        if (!is_sync) {
            s->thread_exited = true;
        }
        slot_snapshot_info_locked(s, &end_info);
        emit_end = true;
        pthread_cond_broadcast(&s_sub_cond);
    }
    pthread_mutex_unlock(&s_sub_lock);

    free(res.final_content);
    ai_runtime_context_free(&sub);

    if (emit_end) {
        emit_event(end_ev, &end_info, end_info.error[0] ? end_info.error : end_info.role);
    }
}

static void*
subagent_worker_thread(void* arg)
{
    subagent_thread_arg_t* targ = (subagent_thread_arg_t*)arg;
    int                    idx = targ->slot_idx;
    unsigned               gen = targ->generation;
    free(targ);
    run_subagent_turn(idx, gen, false, NULL, NULL, NULL, NULL, NULL);
    return NULL;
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
    const subagent_slot_t* s = &s_slots[idx];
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
        if (!s_slots[i].used) {
            return i;
        }
    }
    /* Evict oldest non-running slot */
    int     best = -1;
    int64_t best_ts = 0;
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (should_evict_slot_locked(i)) {
            int64_t ts = s_slots[i].finished_at > 0 ? s_slots[i].finished_at : s_slots[i].updated_at;
            if (best < 0 || ts < best_ts) {
                best = i;
                best_ts = ts;
            }
        }
    }
    if (best >= 0) {
        if (s_slots[best].has_thread) {
            *out_evict_idx = best;
            *out_evict_gen = s_slots[best].generation;
        }
        return best;
    }
    return -1;
}

typedef struct {
    int                  slot_idx;
    unsigned             gen;
    const volatile bool* sync_cancel_token;
    const char*          sync_tool_call_id;
    void (*sync_on_output_chunk)(const char*, const char*, const char*, void*);
    void (*sync_on_file_diff)(const char*, const char*, const char*, void*);
    void* sync_cb_udata;
    bool  done;
} subagent_sync_thread_arg_t;

static void*
subagent_sync_worker_thread(void* raw)
{
    subagent_sync_thread_arg_t* arg = (subagent_sync_thread_arg_t*)raw;
    run_subagent_turn(arg->slot_idx,
                      arg->gen,
                      true,
                      arg->sync_cancel_token,
                      arg->sync_tool_call_id,
                      arg->sync_on_output_chunk,
                      arg->sync_on_file_diff,
                      arg->sync_cb_udata);
    pthread_mutex_lock(&s_sub_lock);
    arg->done = true;
    pthread_cond_broadcast(&s_sub_cond);
    pthread_mutex_unlock(&s_sub_lock);
    return NULL;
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
        set_err(err_buf, err_cap, "task is required");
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
        set_err(err_buf, err_cap, msg);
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
            set_err(err_buf,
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

    pthread_mutex_lock(&s_sub_lock);
    int running_count = 0;
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (s_slots[i].used && s_slots[i].status == CODING_SUBAGENT_RUNNING) {
            running_count++;
        }
    }
    if (running_count >= cur_max_conc) {
        pthread_mutex_unlock(&s_sub_lock);
        char msg[128];
        snprintf(msg,
                 sizeof(msg),
                 "subagent_concurrency_limit: %d/%d subagents currently running",
                 running_count,
                 cur_max_conc);
        set_err(err_buf, err_cap, msg);
        return -1;
    }
    slot_idx = alloc_slot_locked(&evict_idx, &evict_gen);
    if (slot_idx < 0) {
        pthread_mutex_unlock(&s_sub_lock);
        set_err(err_buf, err_cap, "subagent_concurrency_limit: all slots occupied");
        return -1;
    }
    if (evict_idx >= 0) {
        pthread_t th = s_slots[evict_idx].thread;
        s_slots[evict_idx].has_thread = false;
        pthread_mutex_unlock(&s_sub_lock);
        pthread_join(th, NULL);
        pthread_mutex_lock(&s_sub_lock);
    }

    subagent_slot_t* s = &s_slots[slot_idx];
    if (s->used) {
        slot_free_contents_locked(s);
    }
    s->used = true;
    s->generation = s_next_gen++;
    gen = s->generation;
    atomic_init(&s->cancel_flag, false);
    s->cancel_requested = false;
    snprintf(s->agent_id, sizeof(s->agent_id), "sa_%u", s_next_seq++);
    snprintf(s->role, sizeof(s->role), "%s", found_def ? def.name : req_role);
    snprintf(s->parent_agent_id,
             sizeof(s->parent_agent_id),
             "%s",
             opts->parent_agent_id ? opts->parent_agent_id : "");
    make_task_preview(opts->task, s->task_preview, sizeof(s->task_preview));
    snprintf(s->workspace_root, sizeof(s->workspace_root), "%s", eff_ws);
    snprintf(s->base_workspace_root,
             sizeof(s->base_workspace_root),
             "%s",
             opts->workspace_root ? opts->workspace_root : "");
    if (opts->use_worktree && sub_sb != AI_SANDBOX_READ_ONLY && opts->workspace_root &&
        opts->workspace_root[0]) {
        char wt_dir[PATH_MAX] = {0};
        if (sa_create_worktree(opts->workspace_root, wt_dir, sizeof(wt_dir))) {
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
    "- Return concise, factual text-only findings with concrete `file:line` references; never dump raw file or log walls.\n";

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
    s->started_at = now_unix();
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

    slot_snapshot_info_locked(s, &spawned_info);
    pthread_mutex_unlock(&s_sub_lock);

    emit_event("spawned", &spawned_info, spawned_info.task_preview);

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
            if (pthread_create(&sync_thr, NULL, subagent_sync_worker_thread, &sarg) == 0) {
                bool cancel_propagated = false;
                pthread_mutex_lock(&s_sub_lock);
                while (!sarg.done) {
                    if (!cancel_propagated && *opts->sync_cancel_token) {
                        cancel_propagated = true;
                        if (s_slots[slot_idx].used && s_slots[slot_idx].generation == gen) {
                            atomic_store(&s_slots[slot_idx].cancel_flag, true);
                            s_slots[slot_idx].cancel_requested = true;
                        }
                        pthread_cond_broadcast(&s_sub_cond);
                    }
                    struct timespec slice;
                    make_wait_slice(&slice, NULL, 25L);
                    (void)pthread_cond_timedwait(&s_sub_cond, &s_sub_lock, &slice);
                }
                pthread_mutex_unlock(&s_sub_lock);
                pthread_join(sync_thr, NULL);
            } else {
                run_subagent_turn(slot_idx,
                                  gen,
                                  true,
                                  opts->sync_cancel_token,
                                  opts->sync_tool_call_id,
                                  opts->sync_on_output_chunk,
                                  opts->sync_on_file_diff,
                                  opts->sync_cb_udata);
            }
        } else {
            run_subagent_turn(slot_idx,
                              gen,
                              true,
                              opts->sync_cancel_token,
                              opts->sync_tool_call_id,
                              opts->sync_on_output_chunk,
                              opts->sync_on_file_diff,
                              opts->sync_cb_udata);
        }
        pthread_mutex_lock(&s_sub_lock);
        s = &s_slots[slot_idx];
        if (s->used && s->generation == gen) {
            if (out_info) {
                slot_snapshot_info_locked(s, out_info);
            }
            if (out_summary) {
                *out_summary = strdup(s->last_summary ? s->last_summary : "");
            }
            if (s->status != CODING_SUBAGENT_COMPLETED && err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s", s->error[0] ? s->error : "subagent failed");
            }
        }
        pthread_mutex_unlock(&s_sub_lock);
        return 0;
    }

    subagent_thread_arg_t* targ = (subagent_thread_arg_t*)calloc(1, sizeof(*targ));
    if (!targ) {
        pthread_mutex_lock(&s_sub_lock);
        if (s_slots[slot_idx].used && s_slots[slot_idx].generation == gen) {
            slot_free_contents_locked(&s_slots[slot_idx]);
        }
        pthread_mutex_unlock(&s_sub_lock);
        set_err(err_buf, err_cap, "out of memory");
        return -1;
    }
    targ->slot_idx = slot_idx;
    targ->generation = gen;

    pthread_t th;
    if (pthread_create(&th, NULL, subagent_worker_thread, targ) != 0) {
        free(targ);
        pthread_mutex_lock(&s_sub_lock);
        if (s_slots[slot_idx].used && s_slots[slot_idx].generation == gen) {
            slot_free_contents_locked(&s_slots[slot_idx]);
        }
        pthread_mutex_unlock(&s_sub_lock);
        set_err(err_buf, err_cap, "failed to create subagent worker thread");
        return -1;
    }

    pthread_mutex_lock(&s_sub_lock);
    if (s_slots[slot_idx].used && s_slots[slot_idx].generation == gen) {
        s_slots[slot_idx].thread = th;
        s_slots[slot_idx].has_thread = true;
        if (out_info) {
            slot_snapshot_info_locked(&s_slots[slot_idx], out_info);
        }
    } else {
        pthread_mutex_unlock(&s_sub_lock);
        pthread_join(th, NULL);
        set_err(err_buf, err_cap, "subagent slot closed during startup");
        return -1;
    }
    pthread_mutex_unlock(&s_sub_lock);
    return 0;
}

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
        set_err(err_buf, err_cap, "agent_id and message are required");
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

    pthread_mutex_lock(&s_sub_lock);
    int idx = find_slot_by_id_locked(agent_id);
    if (idx < 0) {
        pthread_mutex_unlock(&s_sub_lock);
        set_err(err_buf, err_cap, "agent not found");
        return -1;
    }
    subagent_slot_t* s = &s_slots[idx];
    unsigned         gen = s->generation;

    if (s->status == CODING_SUBAGENT_RUNNING) {
        /* Steer running agent at next tool boundary */
        snprintf(s->pending_steer, sizeof(s->pending_steer), "%s", message);
        s->has_pending_steer = true;
        s->updated_at = now_unix();
        coding_subagent_info_t ev_info;
        slot_snapshot_info_locked(s, &ev_info);
        pthread_mutex_unlock(&s_sub_lock);

        if (out_steered) {
            *out_steered = true;
        }
        emit_event("steered", &ev_info, message);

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
        pthread_mutex_unlock(&s_sub_lock);
        pthread_join(old_th, NULL);
        pthread_mutex_lock(&s_sub_lock);
        s = &s_slots[idx];
        if (!s->used || s->generation != gen) {
            pthread_mutex_unlock(&s_sub_lock);
            set_err(err_buf, err_cap, "agent was closed");
            return -1;
        }
    }

    /* Enforce max_concurrent */
    int running_count = 0;
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (s_slots[i].used && s_slots[i].status == CODING_SUBAGENT_RUNNING) {
            running_count++;
        }
    }
    if (running_count >= s_max_concurrent) {
        pthread_mutex_unlock(&s_sub_lock);
        char msg[128];
        snprintf(msg,
                 sizeof(msg),
                 "subagent_concurrency_limit: %d/%d subagents currently running",
                 running_count,
                 s_max_concurrent);
        set_err(err_buf, err_cap, msg);
        return -1;
    }

    atomic_store(&s->cancel_flag, false);
    s->cancel_requested = false;
    s->thread_exited = false;
    s->status = CODING_SUBAGENT_RUNNING;
    s->error[0] = '\0';
    s->current_tool[0] = '\0';
    s->updated_at = now_unix();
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
        pthread_mutex_unlock(&s_sub_lock);
        set_err(err_buf, err_cap, "out of memory");
        return -1;
    }
    targ->slot_idx = idx;
    targ->generation = gen;

    pthread_t th;
    if (pthread_create(&th, NULL, subagent_worker_thread, targ) != 0) {
        free(targ);
        s->status = CODING_SUBAGENT_FAILED;
        snprintf(s->error, sizeof(s->error), "failed to create worker thread");
        pthread_mutex_unlock(&s_sub_lock);
        set_err(err_buf, err_cap, "failed to create worker thread");
        return -1;
    }
    s->thread = th;
    s->has_thread = true;
    if (out_info) {
        slot_snapshot_info_locked(s, out_info);
    }
    pthread_mutex_unlock(&s_sub_lock);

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
    make_abs_deadline(&deadline, timeout_ms);

    int      tracked_idx[CODING_SUBAGENT_MAX_SLOTS];
    unsigned tracked_gen[CODING_SUBAGENT_MAX_SLOTS];
    size_t   tracked_n = 0;

    pthread_mutex_lock(&s_sub_lock);
    if (agent_ids && id_count > 0) {
        for (size_t i = 0; i < id_count && tracked_n < CODING_SUBAGENT_MAX_SLOTS; i++) {
            int idx = find_slot_by_id_locked(agent_ids[i]);
            if (idx < 0) {
                pthread_mutex_unlock(&s_sub_lock);
                set_err(err_buf, err_cap, "agent not found");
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
                tracked_gen[tracked_n] = s_slots[idx].generation;
                tracked_n++;
            }
        }
    } else {
        for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS && tracked_n < CODING_SUBAGENT_MAX_SLOTS; i++) {
            if (s_slots[i].used) {
                tracked_idx[tracked_n] = i;
                tracked_gen[tracked_n] = s_slots[i].generation;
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
                if (s_slots[idx].used && s_slots[idx].generation == tracked_gen[k] &&
                    s_slots[idx].status == CODING_SUBAGENT_RUNNING) {
                    atomic_store(&s_slots[idx].cancel_flag, true);
                    s_slots[idx].cancel_requested = true;
                }
            }
            pthread_cond_broadcast(&s_sub_cond);
            break;
        }
        size_t done_n = 0;
        for (size_t k = 0; k < tracked_n; k++) {
            int idx = tracked_idx[k];
            if (!s_slots[idx].used || s_slots[idx].generation != tracked_gen[k] ||
                s_slots[idx].status != CODING_SUBAGENT_RUNNING) {
                done_n++;
            }
        }
        if ((wait_all && done_n == tracked_n) || (!wait_all && done_n > 0)) {
            break;
        }
        struct timespec now_ts;
        clock_gettime(CLOCK_REALTIME, &now_ts);
        if (timespec_is_reached(&now_ts, &deadline)) {
            timed_out = true;
            break;
        }
        struct timespec slice;
        make_wait_slice(&slice, &deadline, 25L);
        int rc = pthread_cond_timedwait(&s_sub_cond, &s_sub_lock, &slice);
        if (rc == ETIMEDOUT && timespec_is_reached(&slice, &deadline)) {
            timed_out = true;
            break;
        }
    }

    size_t out_n = 0;
    for (size_t k = 0; k < tracked_n && out_n < max_items; k++) {
        int idx = tracked_idx[k];
        if (!s_slots[idx].used || s_slots[idx].generation != tracked_gen[k]) {
            continue;
        }
        if (out_infos) {
            slot_snapshot_info_locked(&s_slots[idx], &out_infos[out_n]);
        }
        if (out_summaries) {
            out_summaries[out_n] =
                strdup(s_slots[idx].last_summary ? s_slots[idx].last_summary : "");
        }
        out_n++;
    }
    pthread_mutex_unlock(&s_sub_lock);

    if (out_count) {
        *out_count = out_n;
    }
    if (out_timed_out) {
        *out_timed_out = timed_out;
    }
    if (cancelled) {
        set_err(err_buf, err_cap, "cancelled");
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
    pthread_mutex_lock(&s_sub_lock);
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS && count < max_items; i++) {
        if (s_slots[i].used) {
            slot_snapshot_info_locked(&s_slots[i], &out_infos[count++]);
        }
    }
    pthread_mutex_unlock(&s_sub_lock);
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
    pthread_mutex_lock(&s_sub_lock);
    int idx = find_slot_by_id_locked(agent_id);
    if (idx < 0) {
        pthread_mutex_unlock(&s_sub_lock);
        return -1;
    }
    if (out_info) {
        slot_snapshot_info_locked(&s_slots[idx], out_info);
    }
    if (out_summary) {
        *out_summary = strdup(s_slots[idx].last_summary ? s_slots[idx].last_summary : "");
    }
    if (out_log) {
        *out_log = strdup(s_slots[idx].log_buf ? s_slots[idx].log_buf : "");
    }
    pthread_mutex_unlock(&s_sub_lock);
    return 0;
}

int
coding_subagent_cancel(const char* agent_id_or_all, char* err_buf, size_t err_cap)
{
    if (!agent_id_or_all || !agent_id_or_all[0]) {
        set_err(err_buf, err_cap, "agent_id is required");
        return -1;
    }
    bool all = (strcmp(agent_id_or_all, "all") == 0);
    int  matched = 0;

    pthread_mutex_lock(&s_sub_lock);
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (!s_slots[i].used) {
            continue;
        }
        if (!all && strcmp(s_slots[i].agent_id, agent_id_or_all) != 0) {
            continue;
        }
        matched++;
        atomic_store(&s_slots[i].cancel_flag, true);
        s_slots[i].cancel_requested = true;
        pthread_cond_broadcast(&s_sub_cond);
    }
    pthread_mutex_unlock(&s_sub_lock);

    if (!all && matched == 0) {
        set_err(err_buf, err_cap, "agent not found");
        return -1;
    }
    return 0;
}

int
coding_subagent_close(const char* agent_id_or_all, char* err_buf, size_t err_cap)
{
    if (!agent_id_or_all || !agent_id_or_all[0]) {
        set_err(err_buf, err_cap, "agent_id is required");
        return -1;
    }
    bool all = (strcmp(agent_id_or_all, "all") == 0);

    int                    idxs[CODING_SUBAGENT_MAX_SLOTS];
    unsigned               gens[CODING_SUBAGENT_MAX_SLOTS];
    coding_subagent_info_t closed_infos[CODING_SUBAGENT_MAX_SLOTS];
    size_t                 cnt = 0;

    pthread_mutex_lock(&s_sub_lock);
    for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
        if (!s_slots[i].used) {
            continue;
        }
        if (!all && strcmp(s_slots[i].agent_id, agent_id_or_all) != 0) {
            continue;
        }
        s_slots[i].closing = true;
        atomic_store(&s_slots[i].cancel_flag, true);
        s_slots[i].cancel_requested = true;
        idxs[cnt] = i;
        gens[cnt] = s_slots[i].generation;
        slot_snapshot_info_locked(&s_slots[i], &closed_infos[cnt]);
        cnt++;
    }
    pthread_cond_broadcast(&s_sub_cond);
    pthread_mutex_unlock(&s_sub_lock);

    if (!all && cnt == 0) {
        set_err(err_buf, err_cap, "agent not found");
        return -1;
    }

    for (size_t k = 0; k < cnt; k++) {
        join_slot_thread_unlocked(idxs[k], gens[k]);
        pthread_mutex_lock(&s_sub_lock);
        if (s_slots[idxs[k]].used && s_slots[idxs[k]].generation == gens[k]) {
            slot_free_contents_locked(&s_slots[idxs[k]]);
        }
        pthread_cond_broadcast(&s_sub_cond);
        pthread_mutex_unlock(&s_sub_lock);
        emit_event("closed", &closed_infos[k], "closed");
    }
    return 0;
}

void
coding_subagent_shutdown_all(void)
{
    (void)coding_subagent_close("all", NULL, 0);
}
