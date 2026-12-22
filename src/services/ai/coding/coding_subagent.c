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
static int                      s_max_concurrent = CODING_SUBAGENT_DEFAULT_MAX_CONCURRENT;
static int                      s_max_depth = CODING_SUBAGENT_DEFAULT_MAX_DEPTH;
static int                      s_default_max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;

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

static void
slot_free_contents_locked(subagent_slot_t* s)
{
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
    builtins[n].mode = AI_SANDBOX_READ_ONLY;
    builtins[n].has_mode = true;
    builtins[n].max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    snprintf(builtins[n].tools,
             sizeof(builtins[n].tools),
             "read_file,list_dir,find_files,search_files,view_image,list_mcp_resources,read_mcp_resource");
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
    builtins[n].mode = AI_SANDBOX_READ_ONLY;
    builtins[n].has_mode = true;
    builtins[n].max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    snprintf(builtins[n].tools,
             sizeof(builtins[n].tools),
             "read_file,list_dir,find_files,search_files,shell_exec,list_mcp_resources,read_mcp_resource");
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
                int   active_list = 0; /* 1=tools, 2=disallowed_tools */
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
        if (fl < 4 || strcasecmp(fn + fl - 3, ".md") != 0) {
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
                memcpy(names[i], names[j], sizeof(tmp));
                memcpy(names[j], tmp, sizeof(tmp));
            }
        }
    }

    for (size_t i = 0; i < nfiles && *count < max_items; i++) {
        char fp[PATH_MAX];
        if (snprintf(fp, sizeof(fp), "%s/%s", dir_path, names[i]) >= (int)sizeof(fp)) {
            continue;
        }
        coding_subagent_def_t def;
        if (parse_agent_def_file(fp, source, workspace_restricted, &def)) {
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

char*
coding_subagent_build_l1_prompt(const char* workspace_root)
{
    coding_subagent_def_t defs[32];
    size_t                n = coding_subagent_discover_defs(workspace_root, defs, 32);
    if (n == 0) {
        return NULL;
    }
    size_t cap = 4096;
    char*  buf = (char*)malloc(cap);
    if (!buf) {
        return NULL;
    }
    size_t pos = 0;
    pos += (size_t)snprintf(
        buf + pos,
        cap - pos,
        "\n\n[AVAILABLE SUBAGENT ROLES]\n"
        "Use `delegate_task` for bounded synchronous delegation, or `spawn_agent` / "
        "`wait_agent` / `send_to_agent` / `list_agents` / `close_agent` for parallel "
        "async multi-turn subagents:\n");
    for (size_t i = 0; i < n && pos + 256 < cap; i++) {
        pos += (size_t)snprintf(buf + pos,
                                cap - pos,
                                "- `%s` (%s, %s): %s\n",
                                defs[i].name,
                                defs[i].source,
                                ai_sandbox_mode_to_string(defs[i].mode),
                                defs[i].description);
    }
    return buf;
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
            "tools: read_file,list_dir,find_files,search_files\n"
            "---\n\n"
            "Focus strictly on the delegated task and return a concise, factual report with file:line references.\n",
            name,
            desc,
            ai_sandbox_mode_to_string(mode));
    fclose(f);
    if (out_path && path_cap > 0) {
        snprintf(out_path, path_cap, "%s", fp);
    }
    return 0;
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

    const char* req_role = (opts->role && opts->role[0]) ? opts->role : "default";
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
    snprintf(s->system_prompt,
             sizeof(s->system_prompt),
             "%s",
             def.system_prompt[0]
                 ? def.system_prompt
                 : "Focused delegated sub-task (return a concise, factual report with concrete file paths and line numbers):");
    s->enable_web_search = opts->enable_web_search;
    s->downgraded = downgraded;
    s->user_id = opts->user_id;
    s->depth = opts->parent_depth + 1;
    s->max_depth = eff_max_depth;
    s->max_turns = max_turns;
    s->status = CODING_SUBAGENT_RUNNING;
    s->started_at = now_unix();
    s->updated_at = s->started_at;

    s->history = csilk_json_array();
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

    size_t plen = strlen(opts->task) + strlen(s->system_prompt) + 32;
    char*  prompt = (char*)malloc(plen);
    if (!prompt) {
        slot_free_contents_locked(s);
        pthread_mutex_unlock(&s_sub_lock);
        set_err(err_buf, err_cap, "out of memory");
        return -1;
    }
    snprintf(prompt, plen, "%s\n\n%s", s->system_prompt, opts->task);
    csilk_json_t* umsg = csilk_json_object();
    csilk_json_add_string(umsg, "role", "user");
    csilk_json_add_string(umsg, "content", prompt);
    csilk_json_array_append(s->history, umsg);
    free(prompt);

    slot_snapshot_info_locked(s, &spawned_info);
    pthread_mutex_unlock(&s_sub_lock);

    emit_event("spawned", &spawned_info, spawned_info.task_preview);

    if (!opts->background) {
        run_subagent_turn(slot_idx,
                          gen,
                          true,
                          opts->sync_cancel_token,
                          opts->sync_tool_call_id,
                          opts->sync_on_output_chunk,
                          opts->sync_on_file_diff,
                          opts->sync_cb_udata);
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
            return coding_subagent_wait(
                ids, 1, true, timeout_ms, out_info, out_summary, 1, &cnt, &timed_out, err_buf, err_cap);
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
        return coding_subagent_wait(
            ids, 1, true, timeout_ms, out_info, out_summary, 1, &cnt, &timed_out, err_buf, err_cap);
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
    while (tracked_n > 0) {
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
        int rc = pthread_cond_timedwait(&s_sub_cond, &s_sub_lock, &deadline);
        if (rc == ETIMEDOUT) {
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
    return 0;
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
