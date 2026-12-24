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

bool
coding_sa_resolve_subagent_cwd(const char* base_ws, const char* req_cwd, char* out_ws, size_t out_cap)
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

bool
coding_sa_should_evict_slot_locked(int idx)
{
    const subagent_slot_t* s = &g_coding_sa_slots[idx];
    if (!s->used) {
        return true;
    }
    return (s->status != CODING_SUBAGENT_RUNNING);
}

int
coding_sa_alloc_slot_locked(int* out_evict_idx, unsigned* out_evict_gen)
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
        if (coding_sa_should_evict_slot_locked(i)) {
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

