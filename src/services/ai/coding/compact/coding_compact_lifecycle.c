#include "services/ai/coding/compact/coding_compact_priv.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* Session-scoped sidecar harvest / validation / purge                        */
/* -------------------------------------------------------------------------- */

static bool
sidecar_bounds_and_fingerprint_ok(const coding_compact_sidecar_t* sc,
                                  const csilk_ai_message_t*       msgs,
                                  size_t                          mc)
{
    if (!sc || sc->summarized_end > mc || sc->drain_to == 0 || sc->drain_to >= mc ||
        sc->drain_to > sc->summarized_end) {
        return false;
    }
    char* fp = coding_compact_semantic_fingerprint_ai(msgs, mc, sc->summarized_end);
    if (!fp) {
        return false;
    }
    bool ok = sc->semantic_fingerprint && strcmp(fp, sc->semantic_fingerprint) == 0;
    free(fp);
    return ok;
}

bool
coding_compact_precompute_harvest_session(const char*              session_id,
                                          const csilk_ai_message_t* msgs,
                                          size_t                   mc,
                                          char**                   out_summary,
                                          size_t*                  out_tokens)
{
    if (out_summary) {
        *out_summary = NULL;
    }
    if (out_tokens) {
        *out_tokens = 0;
    }
    if (!out_summary || !out_tokens || !msgs || mc == 0 || !session_id || !session_id[0]) {
        return false;
    }
    char* path = coding_compact_precompute_sidecar_path(session_id);
    if (!path) {
        return false;
    }
    coding_compact_sidecar_t sc;
    memset(&sc, 0, sizeof(sc));
    if (!coding_compact_precompute_sidecar_load(path, &sc)) {
        free(path);
        return false;
    }
    if (!sidecar_bounds_and_fingerprint_ok(&sc, msgs, mc)) {
        unlink(path);
        coding_compact_sidecar_free(&sc);
        free(path);
        return false;
    }
    *out_summary = strdup(sc.summary);
    *out_tokens = coding_compact_estimate_text_tokens(sc.summary);
    unlink(path); /* consumed once */
    coding_compact_sidecar_free(&sc);
    free(path);
    coding_compact_precompute_clear_ready();
    return *out_summary != NULL;
}

bool
coding_compact_precompute_invalidate_session(const char*              session_id,
                                             const csilk_ai_message_t* msgs,
                                             size_t                   mc)
{
    (void)msgs;
    (void)mc;
    if (!session_id || !session_id[0]) {
        return false;
    }
    char* path = coding_compact_precompute_sidecar_path(session_id);
    if (!path) {
        return false;
    }
    bool existed = (access(path, F_OK) == 0);
    if (existed) {
        unlink(path);
    }
    free(path);
    coding_compact_precompute_cancel_session(session_id);
    return existed;
}

void
coding_compact_precompute_purge_session(const char* session_id)
{
    if (!session_id || !session_id[0]) {
        return;
    }
    char* path = coding_compact_precompute_sidecar_path(session_id);
    if (path) {
        unlink(path);
        free(path);
    }
    coding_compact_precompute_cancel_session(session_id);
}

void
coding_compact_precompute_purge_all(void)
{
    coding_compact_precompute_cancel();
    char* dir = coding_compact_precompute_sidecar_dir();
    if (dir) {
        DIR* d = opendir(dir);
        if (d) {
            struct dirent* ent;
            while ((ent = readdir(d)) != NULL) {
                if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
                    continue;
                }
                if (strstr(ent->d_name, ".precompact.json") == NULL) {
                    continue;
                }
                char path[4096];
                int  n = snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
                if (n > 0 && (size_t)n < sizeof(path)) {
                    unlink(path);
                }
            }
            closedir(d);
        }
        free(dir);
    }
}

/* -------------------------------------------------------------------------- */
/* Giant-turn safe split target                                               */
/* -------------------------------------------------------------------------- */

bool
coding_compact_split_is_safe_ai(const csilk_ai_message_t* msgs, size_t mc, size_t idx)
{
    if (!msgs || idx == 0 || idx > mc) {
        return false;
    }
    if (idx < mc && msgs[idx].role && strcmp(msgs[idx].role, "tool") == 0) {
        return false;
    }
    if (idx > 0 && msgs[idx - 1].tool_call_count > 0 && idx < mc) {
        return false;
    }
    return true;
}

bool
coding_compact_compute_precompute_target_ai(const csilk_ai_message_t*       msgs,
                                            size_t                          mc,
                                            size_t                          sys_end,
                                            size_t                          tokens_before,
                                            const coding_compact_options_t* opts,
                                            size_t*                         out_summarize_end,
                                            bool*                           out_giant_turn_split)
{
    if (out_summarize_end) {
        *out_summarize_end = 0;
    }
    if (out_giant_turn_split) {
        *out_giant_turn_split = false;
    }
    if (!msgs || mc == 0 || !out_summarize_end || sys_end >= mc) {
        return false;
    }
    size_t split = coding_compact_compute_split_ai(msgs, mc, sys_end, tokens_before, opts);
    bool   original_safe = coding_compact_split_is_safe_ai(msgs, mc, split);
    if (!original_safe) {
        size_t probe = split;
        while (probe < mc && !coding_compact_split_is_safe_ai(msgs, mc, probe)) {
            probe++;
        }
        if (probe < mc) {
            split = probe;
        } else {
            probe = split;
            while (probe > sys_end && !coding_compact_split_is_safe_ai(msgs, mc, probe)) {
                probe--;
            }
            if (probe <= sys_end || !coding_compact_split_is_safe_ai(msgs, mc, probe)) {
                return false;
            }
            split = probe;
        }
    }
    if (!coding_compact_split_is_safe_ai(msgs, mc, split) || split <= sys_end || split >= mc) {
        return false;
    }

    int    ctx_win = coding_compact_resolve_context_window_for_model(
        opts ? opts->context_window : 0, opts ? opts->model : NULL);
    size_t keep_budget = (opts && opts->keep_recent_tokens > 0)
                             ? opts->keep_recent_tokens
                             : ((size_t)ctx_win / 6 < 16000 ? (size_t)ctx_win / 6 : 16000);
    bool giant = !original_safe || (keep_budget > 0 && tokens_before > keep_budget * 2);
    *out_summarize_end = split;
    if (out_giant_turn_split) {
        *out_giant_turn_split = giant;
    }
    return true;
}

/* -------------------------------------------------------------------------- */
/* Cold-cache fold policy                                                     */
/* -------------------------------------------------------------------------- */

#define CODING_COMPACT_COLD_CACHE_IDLE_MS 300000ULL

bool
coding_compact_cache_is_cold(uint64_t last_activity_ms,
                             uint64_t now_ms,
                             bool     has_timestamp,
                             size_t   used_tokens)
{
    if (!has_timestamp) {
        return used_tokens == 0;
    }
    if (now_ms < last_activity_ms) {
        return false;
    }
    return (now_ms - last_activity_ms) >= CODING_COMPACT_COLD_CACHE_IDLE_MS;
}

size_t
coding_compact_cold_fold_threshold_tokens(size_t budget_tokens, size_t used_tokens)
{
    if (budget_tokens == 0) {
        return 2000;
    }
    size_t threshold = budget_tokens * 35 / 1000; /* 3.5% floor ratio */
    if (used_tokens > budget_tokens * 30 / 100) {
        threshold = budget_tokens * 20 / 1000; /* cache likely warm */
    }
    if (threshold < 2000) {
        threshold = 2000;
    }
    if (threshold > 24000) {
        threshold = 24000;
    }
    return threshold;
}
