#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/context/coding_memories.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>

static pthread_mutex_t s_ctx_ovr_lock = PTHREAD_MUTEX_INITIALIZER;
static char            s_personality[24] = "pragmatic";
static char            s_developer_instructions[8192];
static char            s_model_instructions_file[PATH_MAX];
static size_t          s_doc_max_bytes = 0;
static char            s_doc_fallbacks[8][64];
static size_t          s_doc_fallback_count = 0;
static char            s_verbosity[16];
static char            s_service_tier[16];
static char            s_reasoning_summary[16];
static bool            s_plan_mode = false;

void
coding_context_set_plan_mode(bool enabled)
{
    pthread_mutex_lock(&s_ctx_ovr_lock);
    s_plan_mode = enabled;
    pthread_mutex_unlock(&s_ctx_ovr_lock);
}

bool
coding_context_get_plan_mode(void)
{
    pthread_mutex_lock(&s_ctx_ovr_lock);
    bool v = s_plan_mode;
    pthread_mutex_unlock(&s_ctx_ovr_lock);
    return v;
}

const char*
coding_context_plan_mode_prompt(void)
{
    return "\n\n[COLLABORATION MODE: PLAN]\n"
           "Read-only exploration and design; do NOT edit files or run mutating commands.\n"
           "1. Explore with read-only tools first; use `request_user_input` for key ambiguities.\n"
           "2. Wrap your final plan in `<proposed_plan>...</proposed_plan>` with goal, exact files, ordered steps/edge cases, and verification commands.\n";
}

void
coding_context_set_doc_config(size_t max_bytes,
                              const char (*fallbacks)[64],
                              size_t fallback_count)
{
    pthread_mutex_lock(&s_ctx_ovr_lock);
    s_doc_max_bytes = max_bytes;
    s_doc_fallback_count = 0;
    if (fallbacks && fallback_count > 0) {
        for (size_t i = 0; i < fallback_count && s_doc_fallback_count < 8; i++) {
            if (fallbacks[i][0] && strchr(fallbacks[i], '/') == NULL &&
                strstr(fallbacks[i], "..") == NULL) {
                snprintf(s_doc_fallbacks[s_doc_fallback_count++], 64, "%s", fallbacks[i]);
            }
        }
    }
    pthread_mutex_unlock(&s_ctx_ovr_lock);
}

void
coding_context_set_verbosity(const char* verbosity)
{
    pthread_mutex_lock(&s_ctx_ovr_lock);
    if (!verbosity || !verbosity[0]) {
        s_verbosity[0] = '\0';
    } else if (strcasecmp(verbosity, "low") == 0) {
        snprintf(s_verbosity, sizeof(s_verbosity), "low");
    } else if (strcasecmp(verbosity, "medium") == 0) {
        snprintf(s_verbosity, sizeof(s_verbosity), "medium");
    } else if (strcasecmp(verbosity, "high") == 0) {
        snprintf(s_verbosity, sizeof(s_verbosity), "high");
    } else {
        s_verbosity[0] = '\0';
    }
    pthread_mutex_unlock(&s_ctx_ovr_lock);
}

void
coding_context_get_verbosity(char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    pthread_mutex_lock(&s_ctx_ovr_lock);
    snprintf(out, cap, "%s", s_verbosity);
    pthread_mutex_unlock(&s_ctx_ovr_lock);
}

void
coding_context_set_model_wire_opts(const char* service_tier,
                                   const char* reasoning_summary)
{
    pthread_mutex_lock(&s_ctx_ovr_lock);
    if (service_tier) {
        if (!service_tier[0] || strcasecmp(service_tier, "auto") == 0 ||
            strcasecmp(service_tier, "default") == 0 || strcasecmp(service_tier, "off") == 0) {
            s_service_tier[0] = '\0';
        } else if (strcasecmp(service_tier, "fast") == 0 || strcasecmp(service_tier, "on") == 0) {
            snprintf(s_service_tier, sizeof(s_service_tier), "fast");
        } else if (strcasecmp(service_tier, "priority") == 0) {
            snprintf(s_service_tier, sizeof(s_service_tier), "priority");
        } else if (strcasecmp(service_tier, "flex") == 0) {
            snprintf(s_service_tier, sizeof(s_service_tier), "flex");
        }
    }
    if (reasoning_summary) {
        if (!reasoning_summary[0]) {
            s_reasoning_summary[0] = '\0';
        } else if (strcasecmp(reasoning_summary, "auto") == 0) {
            snprintf(s_reasoning_summary, sizeof(s_reasoning_summary), "auto");
        } else if (strcasecmp(reasoning_summary, "concise") == 0) {
            snprintf(s_reasoning_summary, sizeof(s_reasoning_summary), "concise");
        } else if (strcasecmp(reasoning_summary, "detailed") == 0) {
            snprintf(s_reasoning_summary, sizeof(s_reasoning_summary), "detailed");
        } else if (strcasecmp(reasoning_summary, "none") == 0) {
            snprintf(s_reasoning_summary, sizeof(s_reasoning_summary), "none");
        }
    }
    pthread_mutex_unlock(&s_ctx_ovr_lock);
}

void
coding_context_get_model_wire_opts(char*  out_service_tier,
                                   size_t tier_cap,
                                   char*  out_reasoning_summary,
                                   size_t sum_cap)
{
    pthread_mutex_lock(&s_ctx_ovr_lock);
    if (out_service_tier && tier_cap > 0) {
        snprintf(out_service_tier, tier_cap, "%s", s_service_tier);
    }
    if (out_reasoning_summary && sum_cap > 0) {
        snprintf(out_reasoning_summary, sum_cap, "%s", s_reasoning_summary);
    }
    pthread_mutex_unlock(&s_ctx_ovr_lock);
}

void
coding_context_set_overrides(const char* personality,
                             const char* developer_instructions,
                             const char* model_instructions_file)
{
    pthread_mutex_lock(&s_ctx_ovr_lock);
    if (personality && personality[0]) {
        if (strcasecmp(personality, "friendly") == 0) {
            snprintf(s_personality, sizeof(s_personality), "friendly");
        } else if (strcasecmp(personality, "terse") == 0) {
            snprintf(s_personality, sizeof(s_personality), "terse");
        } else {
            snprintf(s_personality, sizeof(s_personality), "pragmatic");
        }
    }
    if (developer_instructions) {
        snprintf(s_developer_instructions, sizeof(s_developer_instructions), "%s", developer_instructions);
    }
    if (model_instructions_file) {
        snprintf(s_model_instructions_file, sizeof(s_model_instructions_file), "%s", model_instructions_file);
    }
    pthread_mutex_unlock(&s_ctx_ovr_lock);
}

void
coding_context_get_personality(char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    pthread_mutex_lock(&s_ctx_ovr_lock);
    snprintf(out, cap, "%s", s_personality[0] ? s_personality : "pragmatic");
    pthread_mutex_unlock(&s_ctx_ovr_lock);
}

#define CODING_AGENTS_MD_DEFAULT_MAX_BYTES 32768
#define CODING_AGENTS_MD_MIN_BYTES         4096
#define CODING_AGENTS_MD_MAX_BYTES         131072
#define CODING_MAX_INSTRUCTION_FILES       34

static bool
get_pico_home_ctx(char* out, size_t cap)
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

static size_t
effective_doc_budget(void)
{
    pthread_mutex_lock(&s_ctx_ovr_lock);
    size_t cfg_budget = s_doc_max_bytes;
    pthread_mutex_unlock(&s_ctx_ovr_lock);
    if (cfg_budget >= CODING_AGENTS_MD_MIN_BYTES && cfg_budget <= CODING_AGENTS_MD_MAX_BYTES) {
        return cfg_budget;
    }
    const char* env = getenv("PICO_AGENT_DOC_MAX_BYTES");
    if (env && env[0]) {
        long v = atol(env);
        if (v >= CODING_AGENTS_MD_MIN_BYTES && v <= CODING_AGENTS_MD_MAX_BYTES) {
            return (size_t)v;
        }
    }
    return CODING_AGENTS_MD_DEFAULT_MAX_BYTES;
}

static bool
push_unique_regular_file(const char* path, char out_paths[][PATH_MAX], size_t* count, size_t max_paths)
{
    if (!path || !path[0] || *count >= max_paths) {
        return false;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    char real_p[PATH_MAX];
    const char* canon = realpath(path, real_p) ? real_p : path;
    for (size_t i = 0; i < *count; i++) {
        if (strcmp(out_paths[i], canon) == 0) {
            return false;
        }
    }
    snprintf(out_paths[(*count)++], PATH_MAX, "%s", canon);
    return true;
}

size_t
coding_discover_instruction_files(const char* workspace_root,
                                  char        out_paths[][PATH_MAX],
                                  size_t      max_paths)
{
    if (!out_paths || max_paths == 0) {
        return 0;
    }
    size_t count = 0;

    char   fb_names[8][64];
    size_t fb_count = 0;
    pthread_mutex_lock(&s_ctx_ovr_lock);
    fb_count = s_doc_fallback_count;
    if (fb_count > 0) {
        memcpy(fb_names, s_doc_fallbacks, sizeof(fb_names));
    }
    pthread_mutex_unlock(&s_ctx_ovr_lock);

    /* 1. Global user instruction file */
    char pico_home[PATH_MAX];
    if (get_pico_home_ctx(pico_home, sizeof(pico_home))) {
        char cand[PATH_MAX];
        bool picked_global = false;
        if (snprintf(cand, sizeof(cand), "%s/AGENTS.override.md", pico_home) < (int)sizeof(cand) &&
            push_unique_regular_file(cand, out_paths, &count, max_paths)) {
            picked_global = true;
        } else if (snprintf(cand, sizeof(cand), "%s/AGENTS.md", pico_home) < (int)sizeof(cand) &&
                   push_unique_regular_file(cand, out_paths, &count, max_paths)) {
            picked_global = true;
        }
        if (!picked_global) {
            for (size_t fi = 0; fi < fb_count && count < max_paths; fi++) {
                if (snprintf(cand, sizeof(cand), "%s/%s", pico_home, fb_names[fi]) < (int)sizeof(cand) &&
                    push_unique_regular_file(cand, out_paths, &count, max_paths)) {
                    break;
                }
            }
        }
    }
    if (!getenv("PICO_AGENT_HOME")) {
        const char* home = getenv("HOME");
        if (home && home[0]) {
            char cand[PATH_MAX];
            if (snprintf(cand, sizeof(cand), "%s/.codex/AGENTS.override.md", home) <
                    (int)sizeof(cand) &&
                push_unique_regular_file(cand, out_paths, &count, max_paths)) {
                /* loaded */
            } else if (snprintf(cand, sizeof(cand), "%s/.codex/AGENTS.md", home) <
                       (int)sizeof(cand)) {
                (void)push_unique_regular_file(cand, out_paths, &count, max_paths);
            }
        }
    }

    if (!workspace_root || !workspace_root[0]) {
        return count;
    }

    char ws_real[PATH_MAX];
    if (!realpath(workspace_root, ws_real)) {
        return count;
    }

    /* 2. Walk upward from ws_real to find git root (max 32 levels) */
    char   chain[32][PATH_MAX];
    size_t chain_len = 0;
    char   cur[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", ws_real);
    bool   found_git = false;

    while (chain_len < 32) {
        snprintf(chain[chain_len++], PATH_MAX, "%s", cur);
        char git_marker[PATH_MAX + 8];
        struct stat st;
        if (snprintf(git_marker, sizeof(git_marker), "%s/.git", cur) < (int)sizeof(git_marker) &&
            stat(git_marker, &st) == 0) {
            found_git = true;
            break;
        }
        char* slash = strrchr(cur, '/');
        if (!slash) {
            break;
        }
        if (slash == cur) {
            if (strcmp(cur, "/") == 0) {
                break;
            }
            cur[1] = '\0';
        } else {
            *slash = '\0';
        }
    }

    size_t start_idx = found_git ? chain_len : 1;
    static const char* const k_names[] = {"AGENTS.override.md", "AGENTS.md", "CLAUDE.md"};
    for (size_t rev = start_idx; rev > 0 && count < max_paths; rev--) {
        const char* dir = chain[rev - 1];
        bool        picked = false;
        for (size_t k = 0; k < sizeof(k_names) / sizeof(k_names[0]); k++) {
            char cand[PATH_MAX];
            if (snprintf(cand, sizeof(cand), "%s/%s", dir, k_names[k]) < (int)sizeof(cand) &&
                push_unique_regular_file(cand, out_paths, &count, max_paths)) {
                picked = true;
                break;
            }
        }
        if (!picked) {
            static const char* const k_dot_agents[] = {
                ".agents/AGENTS.override.md", ".agents/AGENTS.md"};
            for (size_t ak = 0; ak < 2 && count < max_paths; ak++) {
                char cand[PATH_MAX];
                if (snprintf(cand, sizeof(cand), "%s/%s", dir, k_dot_agents[ak]) < (int)sizeof(cand) &&
                    push_unique_regular_file(cand, out_paths, &count, max_paths)) {
                    picked = true;
                    break;
                }
            }
        }
        if (!picked) {
            for (size_t fi = 0; fi < fb_count && count < max_paths; fi++) {
                char cand[PATH_MAX];
                if (snprintf(cand, sizeof(cand), "%s/%s", dir, fb_names[fi]) < (int)sizeof(cand) &&
                    push_unique_regular_file(cand, out_paths, &count, max_paths)) {
                    break;
                }
            }
        }
    }
    return count;
}

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} strbuf_t;

static void
sb_append_n(strbuf_t* sb, const char* s, size_t n)
{
    if (!sb || !s || n == 0) {
        return;
    }
    if (sb->len + n + 1 > sb->cap) {
        size_t ncap = sb->cap == 0 ? 4096 : sb->cap * 2;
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
sb_append(strbuf_t* sb, const char* s)
{
    if (s) {
        sb_append_n(sb, s, strlen(s));
    }
}

static char*
read_file_capped(const char* path, size_t max_bytes)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    char* buf = (char*)malloc(max_bytes + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = fread(buf, 1, max_bytes, fp);
    fclose(fp);
    buf[n] = '\0';
    return buf;
}

static bool
should_skip_entry(const char* name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strcmp(name, ".git") == 0 ||
           strcmp(name, "node_modules") == 0 || strcmp(name, "build") == 0 ||
           strcmp(name, "target") == 0 || strcmp(name, ".cache") == 0;
}

static void
trim_trailing_ws(char* s)
{
    if (!s) {
        return;
    }
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' ||
                       s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
}

int
coding_get_git_diff(const char* workspace_root,
                    char**      out_branch,
                    char**      out_status,
                    char**      out_diff)
{
    if (out_branch) {
        *out_branch = strdup("");
    }
    if (out_status) {
        *out_status = strdup("");
    }
    if (out_diff) {
        *out_diff = strdup("");
    }
    if (!workspace_root || !workspace_root[0]) {
        return -1;
    }

    coding_shell_result_t res;
    if (out_branch) {
        if (coding_shell_run(workspace_root,
                             NULL,
                             "git rev-parse --abbrev-ref HEAD",
                             AI_SANDBOX_READ_ONLY,
                             false,
                             2000,
                             NULL,
                             NULL,
                             NULL,
                             &res) == 0 &&
            res.exit_code == 0 && res.stdout_buf) {
            trim_trailing_ws(res.stdout_buf);
            free(*out_branch);
            *out_branch = strdup(res.stdout_buf);
        }
        coding_shell_result_free(&res);
    }
    if (out_status) {
        if (coding_shell_run(workspace_root,
                             NULL,
                             "git status --short",
                             AI_SANDBOX_READ_ONLY,
                             false,
                             2000,
                             NULL,
                             NULL,
                             NULL,
                             &res) == 0 &&
            res.exit_code == 0 && res.stdout_buf) {
            trim_trailing_ws(res.stdout_buf);
            free(*out_status);
            *out_status = strdup(res.stdout_buf);
        }
        coding_shell_result_free(&res);
    }
    if (out_diff) {
        if (coding_shell_run(workspace_root,
                             NULL,
                             "git diff HEAD",
                             AI_SANDBOX_READ_ONLY,
                             false,
                             4000,
                             NULL,
                             NULL,
                             NULL,
                             &res) == 0 &&
            res.stdout_buf) {
            if (res.exit_code == 0 && res.stdout_buf[0]) {
                free(*out_diff);
                *out_diff = strdup(res.stdout_buf);
            } else {
                coding_shell_result_free(&res);
                if (coding_shell_run(workspace_root,
                                     NULL,
                                     "git diff",
                                     AI_SANDBOX_READ_ONLY,
                                     false,
                                     4000,
                                     NULL,
                                     NULL,
                                     NULL,
                                     &res) == 0 &&
                    res.exit_code == 0 && res.stdout_buf) {
                    free(*out_diff);
                    *out_diff = strdup(res.stdout_buf);
                }
            }
        }
        coding_shell_result_free(&res);
    }
    return 0;
}

static const char* k_coding_instructions =
    "\n\n[CODING AGENT INSTRUCTIONS]\n"
    "You are a local software engineering agent in the user's workspace.\n"
    "- Check `<environment_context>` before calling `list_dir` or `git status`.\n"
    "- Explore with parallel read-only tools, never shell: use `search_files` (with `paths` for multiple targets, `output_mode` to narrow, `context_lines` for surrounding lines), `file_outline`, `read_file` (with `ranges`), and `find_files`. Do not run `grep`/`rg`/`sed`/`cat`/`awk` via `shell_exec` to inspect code — those serialize into one command per turn.\n"
    "- Inspect before editing: use `file_outline` and `search_files` (`output_mode: \"files_with_matches\"` or `\"count\"`) before content, then batch parallel read-only calls (`read_file` with `ranges` for multiple slices).\n"
    "- On truncated output with `log_path` or `spill_path`, read/search that file instead of re-running commands.\n"
    "- Track multi-step work with `update_plan`, but never spend a turn calling `update_plan` alone — pair it with real tool calls.\n"
    "- Honor `[REFERENCED FILES]` from `@path` mentions.\n"
    "- Edit atomically with `apply_patch` (exact replace, diff, delete, or Codex patch) instead of shell rewrites.\n"
    "- Use `shell_exec` or `run_checks` (parallel compact output) to build/test/verify after edits; use `exec_command`/`write_stdin` for interactive sessions.\n"
    "- Use `view_image` for screenshots (delegate multi-image/large-context audits to a subagent returning text only).\n"
    "- Respect sandbox mode (`read-only` = no mutations) and approval policy. Never fabricate tool outputs or test results.\n"
    "\n[OUTPUT FORMAT]\n"
    "- Lead with the answer/result; skip greetings, filler, and task restatement.\n"
    "- Avoid narrating obvious steps, raw logs, or large unmodified code dumps.\n"
    "- Use concise bullets/Markdown when helpful; keep simple answers to 1-3 sentences.\n"
    "- For edits, report only changed `path:line`, what changed, and exact verification outcomes.\n"
    "\n[PROGRESS UPDATES]\n"
    "- While working, keep the user informed as you go.\n"
    "- Before starting, give a one-sentence summary of what you are about to do.\n"
    "- After that, do not narrate every step; provide an update only when you discover something, change direction, hit a blocker, or have completed four or five consecutive steps.\n";

static pthread_mutex_t s_mem_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static bool            s_memories_enabled = true;
static int             s_memories_max_bytes = CODING_MEMORY_DEFAULT_MAX_BYTES;

void
coding_context_set_memories_config(bool enabled, int max_bytes)
{
    pthread_mutex_lock(&s_mem_cfg_lock);
    s_memories_enabled = enabled;
    s_memories_max_bytes = (max_bytes > 0) ? max_bytes : CODING_MEMORY_DEFAULT_MAX_BYTES;
    pthread_mutex_unlock(&s_mem_cfg_lock);
}

char*
coding_build_workspace_prompt(const char*          workspace_root,
                              ai_sandbox_mode_t    sandbox_mode,
                              ai_approval_policy_t approval_policy)
{
    if (!workspace_root || !workspace_root[0]) {
        return NULL;
    }
    strbuf_t sb = {0};
    char     line[512];

    struct utsname uts;
    const char*    os_str = "linux";
    const char*    arch_str = "unknown";
    if (uname(&uts) == 0) {
        os_str = uts.sysname;
        arch_str = uts.machine;
    }

    sb_append(&sb, "\n\n[WORKSPACE CONTEXT]\n");
    bool net_enabled = (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS) ||
                       coding_sandbox_get_default_network_access();
    const char* sb_backend = "direct";
    if (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS) {
        sb_backend = "danger-full-access";
    } else if (coding_bwrap_available()) {
        sb_backend = "bwrap";
    } else if (coding_landlock_available()) {
        sb_backend = "landlock";
    }
    char date_buf[32] = "unknown";
    {
        time_t    now_t = time(NULL);
        struct tm tm_buf;
        if (localtime_r(&now_t, &tm_buf) != NULL) {
            strftime(date_buf, sizeof(date_buf), "%Y-%m-%d", &tm_buf);
        }
    }
    /* Stable prefix first to maximize provider prompt/KV cache hits */
    snprintf(line,
             sizeof(line),
             "- workspace_root: %s\n- sandbox_mode: %s\n- sandbox_backend: %s\n- sandbox_network_access: %s\n- approval_policy: %s\n- platform: %s (%s)\n",
             workspace_root,
             ai_sandbox_mode_to_string(sandbox_mode),
             sb_backend,
             net_enabled ? "enabled" : "disabled",
             ai_approval_policy_to_string(approval_policy),
             os_str,
             arch_str);
    sb_append(&sb, line);
    if (!net_enabled) {
        sb_append(&sb,
                  "- sandbox_constraints: No network; $HOME/system are read-only. Skip installs/fetches; use local tools.\n");
    }

    char   inst_paths[CODING_MAX_INSTRUCTION_FILES][PATH_MAX];
    size_t inst_count =
        coding_discover_instruction_files(workspace_root, inst_paths, CODING_MAX_INSTRUCTION_FILES);
    size_t budget = effective_doc_budget();
    size_t used = 0;
    for (size_t i = 0; i < inst_count && used < budget; i++) {
        struct stat st;
        if (stat(inst_paths[i], &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        size_t rem = budget - used;
        char*  content = read_file_capped(inst_paths[i], rem);
        if (content && content[0]) {
            char hdr[PATH_MAX + 32];
            snprintf(hdr, sizeof(hdr), "\n[INSTRUCTIONS: %s]\n", inst_paths[i]);
            sb_append(&sb, hdr);
            sb_append(&sb, content);
            used += strlen(content);
            if ((size_t)st.st_size > rem) {
                sb_append(&sb, "\n... (truncated)\n");
            }
            sb_append(&sb, "\n");
        }
        free(content);
    }

    sb_append(&sb, k_coding_instructions);

    char pers[24];
    char verb[16];
    char dev_inst[8192];
    char mod_inst_path[PATH_MAX];
    pthread_mutex_lock(&s_ctx_ovr_lock);
    snprintf(pers, sizeof(pers), "%s", s_personality);
    snprintf(verb, sizeof(verb), "%s", s_verbosity);
    snprintf(dev_inst, sizeof(dev_inst), "%s", s_developer_instructions);
    snprintf(mod_inst_path, sizeof(mod_inst_path), "%s", s_model_instructions_file);
    pthread_mutex_unlock(&s_ctx_ovr_lock);

    if (strcmp(pers, "friendly") == 0) {
        sb_append(&sb,
                  "\n[COMMUNICATION STYLE: friendly]\n"
                  "Warm, clear, brief reasoning; crisp edits.\n");
    } else if (strcmp(pers, "terse") == 0) {
        sb_append(&sb,
                  "\n[COMMUNICATION STYLE: terse]\n"
                  "Code-first, ultra-concise; facts, diffs, and verification only.\n");
    } else if (strcmp(pers, "pragmatic") == 0) {
        sb_append(&sb,
                  "\n[COMMUNICATION STYLE: pragmatic]\n"
                  "Direct and concise; lead with verified outcomes.\n");
    }

    if (strcmp(verb, "low") == 0) {
        sb_append(&sb,
                  "\n[VERBOSITY: low]\n"
                  "Short, direct answers; omit extra prose.\n");
    } else if (strcmp(verb, "medium") == 0) {
        sb_append(&sb,
                  "\n[VERBOSITY: medium]\n"
                  "Balanced key reasoning, changes, and verification.\n");
    } else if (strcmp(verb, "high") == 0) {
        sb_append(&sb,
                  "\n[VERBOSITY: high]\n"
                  "Thorough tradeoffs, edge cases, and verification details.\n");
    }

    if (mod_inst_path[0]) {
        char* extra_inst = read_file_capped(mod_inst_path, 16384);
        if (extra_inst && extra_inst[0]) {
            sb_append(&sb, "\n[MODEL INSTRUCTIONS]\n");
            sb_append(&sb, extra_inst);
            sb_append(&sb, "\n");
        }
        free(extra_inst);
    }
    if (dev_inst[0]) {
        sb_append(&sb, "\n[DEVELOPER INSTRUCTIONS]\n");
        sb_append(&sb, dev_inst);
        sb_append(&sb, "\n");
    }
    if (coding_context_get_plan_mode()) {
        sb_append(&sb, coding_context_plan_mode_prompt());
    }

    bool mem_on = true;
    int  mem_budget = CODING_MEMORY_DEFAULT_MAX_BYTES;
    pthread_mutex_lock(&s_mem_cfg_lock);
    mem_on = s_memories_enabled;
    mem_budget = s_memories_max_bytes;
    pthread_mutex_unlock(&s_mem_cfg_lock);
    if (mem_on) {
        char* mem_block = coding_memories_build_prompt(workspace_root, mem_budget);
        if (mem_block && mem_block[0]) {
            sb_append(&sb, mem_block);
        }
        free(mem_block);
    }

    /* Volatile per-turn environment snapshot placed at the end to preserve prefix caching */
    sb_append(&sb, "\n<environment_context>\n");
    snprintf(line, sizeof(line), "- date: %s\n", date_buf);
    sb_append(&sb, line);

    char* branch = NULL;
    char* status = NULL;
    coding_get_git_diff(workspace_root, &branch, &status, NULL);
    if (branch && branch[0]) {
        snprintf(line, sizeof(line), "- git_branch: %s\n", branch);
        sb_append(&sb, line);
    }
    if (status && status[0]) {
        sb_append(&sb, "- git_status:\n");
        const char* p = status;
        size_t      shown_lines = 0;
        size_t      shown_bytes = 0;
        size_t      omitted_lines = 0;
        while (*p) {
            const char* nl = strchr(p, '\n');
            size_t      llen = nl ? (size_t)(nl - p) : strlen(p);
            if (shown_lines < 25 && shown_bytes + llen + 1 <= 1500) {
                sb_append_n(&sb, p, llen);
                sb_append_n(&sb, "\n", 1);
                shown_lines++;
                shown_bytes += llen + 1;
            } else {
                omitted_lines++;
            }
            if (!nl) {
                break;
            }
            p = nl + 1;
        }
        if (omitted_lines > 0) {
            snprintf(line, sizeof(line), "... (+%zu more)\n", omitted_lines);
            sb_append(&sb, line);
        }
    } else if (branch && branch[0]) {
        sb_append(&sb, "- git_status: clean\n");
    }
    free(branch);
    free(status);

    DIR* dir = opendir(workspace_root);
    if (dir) {
        sb_append(&sb, "- top_level_entries: ");
        struct dirent* ent;
        int            shown = 0;
        bool           has_more = false;
        while ((ent = readdir(dir)) != NULL) {
            if (should_skip_entry(ent->d_name)) {
                continue;
            }
            if (shown >= 30) {
                has_more = true;
                break;
            }
            if (shown > 0) {
                sb_append(&sb, ", ");
            }
            sb_append(&sb, ent->d_name);
            shown++;
        }
        if (has_more) {
            sb_append(&sb, ", ...");
        }
        closedir(dir);
        sb_append(&sb, "\n");
    }
    sb_append(&sb, "</environment_context>\n");
    return sb.data;
}

char*
coding_build_remote_workspace_prompt(const char*          workspace_root,
                                     ai_sandbox_mode_t    sandbox_mode,
                                     ai_approval_policy_t approval_policy,
                                     const char*          runner_context)
{
    strbuf_t sb = {0};
    char     line[512];

    sb_append(&sb, "\n\n[REMOTE RUNNER WORKSPACE]\n");
    snprintf(line,
             sizeof(line),
             "- workspace_root: %s\n- sandbox_mode: %s\n- approval_policy: %s\n",
             (workspace_root && workspace_root[0]) ? workspace_root : "(remote)",
             ai_sandbox_mode_to_string(sandbox_mode),
             ai_approval_policy_to_string(approval_policy));
    sb_append(&sb, line);
    sb_append(&sb,
              "All coding tools execute on the user's paired local runner, NOT on the cloud server.\n");
    if (runner_context && runner_context[0]) {
        sb_append(&sb, runner_context);
    } else {
        sb_append(&sb, k_coding_instructions);
    }
    return sb.data;
}
