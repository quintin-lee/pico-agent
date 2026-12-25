#include "services/ai/coding/context/coding_context_priv.h"
#include "services/ai/coding/context/coding_memories.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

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

static pthread_mutex_t s_mem_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static bool            s_memories_enabled = true;
static int             s_memories_max_bytes = CODING_MEMORY_DEFAULT_MAX_BYTES;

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

void
coding_context_set_memories_config(bool enabled, int max_bytes)
{
    pthread_mutex_lock(&s_mem_cfg_lock);
    s_memories_enabled = enabled;
    s_memories_max_bytes = (max_bytes > 0) ? max_bytes : CODING_MEMORY_DEFAULT_MAX_BYTES;
    pthread_mutex_unlock(&s_mem_cfg_lock);
}

size_t
coding_context_priv_effective_doc_budget(void)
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

void
coding_context_priv_copy_prompt_overrides(char*  out_pers,
                                          size_t pers_cap,
                                          char*  out_verb,
                                          size_t verb_cap,
                                          char*  out_dev_inst,
                                          size_t dev_cap,
                                          char*  out_mod_inst_path,
                                          size_t mod_cap)
{
    pthread_mutex_lock(&s_ctx_ovr_lock);
    if (out_pers && pers_cap > 0) {
        snprintf(out_pers, pers_cap, "%s", s_personality);
    }
    if (out_verb && verb_cap > 0) {
        snprintf(out_verb, verb_cap, "%s", s_verbosity);
    }
    if (out_dev_inst && dev_cap > 0) {
        snprintf(out_dev_inst, dev_cap, "%s", s_developer_instructions);
    }
    if (out_mod_inst_path && mod_cap > 0) {
        snprintf(out_mod_inst_path, mod_cap, "%s", s_model_instructions_file);
    }
    pthread_mutex_unlock(&s_ctx_ovr_lock);
}

void
coding_context_priv_get_memories_config(bool* out_enabled, int* out_max_bytes)
{
    pthread_mutex_lock(&s_mem_cfg_lock);
    if (out_enabled) {
        *out_enabled = s_memories_enabled;
    }
    if (out_max_bytes) {
        *out_max_bytes = s_memories_max_bytes;
    }
    pthread_mutex_unlock(&s_mem_cfg_lock);
}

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
