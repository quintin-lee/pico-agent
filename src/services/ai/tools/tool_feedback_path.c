/**
 * @file tool_feedback_path.c
 * @brief Closest-path suggestions ("did you mean?") for missing tool paths,
 *        scanning the nearest existing ancestor and the workspace root.
 */
#include "services/ai/tools/tool_feedback.h"
#include "services/ai/tools/tool_feedback_priv.h"

#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FEEDBACK_MAX_SUGGESTIONS 3
#define FEEDBACK_MAX_SCAN_ENTRIES 4000
#define FEEDBACK_MAX_SUBSCAN_DIRS 80

typedef struct {
    char path[PATH_MAX];
    int  score;
} fb_candidate_t;

static int
fb_stat_is_dir(const char* path)
{
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void
fb_trim_trailing_slashes(char* path)
{
    if (!path) {
        return;
    }
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') {
        path[--n] = '\0';
    }
}

static void
fb_strip_dot_prefix(char* path)
{
    if (!path) {
        return;
    }
    while (strncmp(path, "./", 2) == 0) {
        memmove(path, path + 2, strlen(path + 2) + 1);
    }
}

static int
fb_is_skipped_dir(const char* name)
{
    static const char* const k_skip[] = {
        ".git", "node_modules", "target", "build", "dist", ".pico-agent", ".codex", ".agents",
    };
    for (size_t i = 0; i < sizeof(k_skip) / sizeof(k_skip[0]); i++) {
        if (strcmp(name, k_skip[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static void
fb_consider(fb_candidate_t* best, int* best_n, const char* abs_path, int score)
{
    if (!best || !best_n || !abs_path || !abs_path[0] || score < 0) {
        return;
    }
    for (int i = 0; i < *best_n; i++) {
        if (strcmp(best[i].path, abs_path) == 0) {
            if (score < best[i].score) {
                best[i].score = score;
            }
            return;
        }
    }
    if (*best_n < FEEDBACK_MAX_SUGGESTIONS) {
        snprintf(best[*best_n].path, sizeof(best[*best_n].path), "%s", abs_path);
        best[*best_n].score = score;
        (*best_n)++;
        return;
    }
    int worst = 0;
    for (int i = 1; i < *best_n; i++) {
        if (best[i].score > best[worst].score) {
            worst = i;
        }
    }
    if (score < best[worst].score) {
        snprintf(best[worst].path, sizeof(best[worst].path), "%s", abs_path);
        best[worst].score = score;
    }
}

static void
fb_scan_children(fb_candidate_t* best,
                 int*            best_n,
                 const char*     dir,
                 const char*     base,
                 int*            scanned,
                 int             depth)
{
    if (!dir || !base || !best || !best_n || !scanned || depth < 0) {
        return;
    }
    DIR* d = opendir(dir);
    if (!d) {
        return;
    }
    struct dirent* ent = NULL;
    while ((ent = readdir(d)) != NULL) {
        if (*scanned >= FEEDBACK_MAX_SCAN_ENTRIES) {
            break;
        }
        const char* name = ent->d_name;
        if (!name || !name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        (*scanned)++;
        int score = ai_tool_feedback_name_score(base, name);
        if (score >= 0) {
            char cand[PATH_MAX];
            if (snprintf(cand, sizeof(cand), "%s/%s", dir, name) < (int)sizeof(cand)) {
                fb_consider(best, best_n, cand, score + (depth > 0 ? 3 : 0));
            }
        }
        if (depth > 0 && ent->d_type == DT_DIR && !fb_is_skipped_dir(name)) {
            char sub[PATH_MAX];
            if (snprintf(sub, sizeof(sub), "%s/%s", dir, name) >= (int)sizeof(sub)) {
                continue;
            }
            DIR* sd = opendir(sub);
            if (!sd) {
                continue;
            }
            struct dirent* se = NULL;
            int           sub_dirs = 0;
            while ((se = readdir(sd)) != NULL) {
                if (*scanned >= FEEDBACK_MAX_SCAN_ENTRIES || sub_dirs >= FEEDBACK_MAX_SUBSCAN_DIRS) {
                    break;
                }
                const char* sn = se->d_name;
                if (!sn || !sn[0] || strcmp(sn, ".") == 0 || strcmp(sn, "..") == 0) {
                    continue;
                }
                (*scanned)++;
                int sscore = ai_tool_feedback_name_score(base, sn);
                if (sscore >= 0) {
                    char cand[PATH_MAX];
                    if (snprintf(cand, sizeof(cand), "%s/%s", sub, sn) < (int)sizeof(cand)) {
                        fb_consider(best, best_n, cand, sscore + 5);
                    }
                }
                if (se->d_type == DT_DIR) {
                    sub_dirs++;
                }
            }
            closedir(sd);
        }
    }
    closedir(d);
}

static void
fb_copy_trunc(char* out, size_t out_sz, const char* src)
{
    if (!out || out_sz == 0) {
        return;
    }
    if (!src) {
        out[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= out_sz) {
        n = out_sz - 1;
    }
    memcpy(out, src, n);
    out[n] = '\0';
}

static void
fb_format_display(const char* workspace_root,
                  const char* abs_path,
                  char*       out,
                  size_t      out_sz)
{
    if (!out || out_sz == 0) {
        return;
    }
    out[0] = '\0';
    if (!abs_path) {
        return;
    }
    if (workspace_root && workspace_root[0]) {
        char        root_real[PATH_MAX];
        const char* root = workspace_root;
        if (realpath(workspace_root, root_real)) {
            root = root_real;
        }
        size_t rlen = strlen(root);
        while (rlen > 1 && root[rlen - 1] == '/') {
            rlen--;
        }
        if (strncmp(abs_path, root, rlen) == 0 && abs_path[rlen] == '/') {
            fb_copy_trunc(out, out_sz, abs_path + rlen + 1);
            return;
        }
    }
    fb_copy_trunc(out, out_sz, abs_path);
}

static void
fb_sort_candidates(fb_candidate_t* best, int n)
{
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            if (best[j].score < best[i].score ||
                (best[j].score == best[i].score && strcmp(best[j].path, best[i].path) < 0)) {
                fb_candidate_t tmp = best[i];
                best[i] = best[j];
                best[j] = tmp;
            }
        }
    }
}

int
ai_tool_feedback_suggest_paths(const char* workspace_root,
                               const char* requested_path,
                               char*       out,
                               size_t      out_sz,
                               int         max_suggestions)
{
    if (out && out_sz > 0) {
        out[0] = '\0';
    }
    if (!out || out_sz == 0 || !requested_path || !requested_path[0]) {
        return 0;
    }
    if (max_suggestions <= 0 || max_suggestions > FEEDBACK_MAX_SUGGESTIONS) {
        max_suggestions = FEEDBACK_MAX_SUGGESTIONS;
    }

    char req[PATH_MAX];
    snprintf(req, sizeof(req), "%s", requested_path);
    fb_strip_dot_prefix(req);
    fb_trim_trailing_slashes(req);
    if (req[0] == '\0' || strcmp(req, ".") == 0) {
        return 0;
    }

    char joined[PATH_MAX];
    if (req[0] == '/') {
        snprintf(joined, sizeof(joined), "%s", req);
    } else if (workspace_root && workspace_root[0]) {
        if (snprintf(joined, sizeof(joined), "%s/%s", workspace_root, req) >=
            (int)sizeof(joined)) {
            return 0;
        }
    } else {
        snprintf(joined, sizeof(joined), "%s", req);
    }
    fb_trim_trailing_slashes(joined);

    const char* base = strrchr(joined, '/');
    base = base ? base + 1 : joined;
    if (!base[0] || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
        return 0;
    }

    fb_candidate_t best[FEEDBACK_MAX_SUGGESTIONS];
    memset(best, 0, sizeof(best));
    int best_n = 0;
    int scanned = 0;

    /* Walk up to the nearest existing ancestor directory. */
    char ancestor[PATH_MAX];
    snprintf(ancestor, sizeof(ancestor), "%s", joined);
    char* slash = strrchr(ancestor, '/');
    if (slash) {
        if (slash == ancestor) {
            slash[1] = '\0';
        } else {
            *slash = '\0';
        }
    } else {
        ancestor[0] = '\0';
    }
    int missing_depth = 0;
    while (ancestor[0] && !fb_stat_is_dir(ancestor)) {
        char* s = strrchr(ancestor, '/');
        if (!s) {
            ancestor[0] = '\0';
            break;
        }
        if (s == ancestor) {
            s[1] = '\0';
            break;
        }
        *s = '\0';
        missing_depth++;
    }
    if (ancestor[0] && fb_stat_is_dir(ancestor)) {
        fb_scan_children(best, &best_n, ancestor, base, &scanned, missing_depth > 0 ? 1 : 0);
    }

    /* Fall back to the workspace root (and one level below). */
    if (best_n == 0 && workspace_root && workspace_root[0] && fb_stat_is_dir(workspace_root)) {
        char        root_real[PATH_MAX];
        const char* root = workspace_root;
        if (realpath(workspace_root, root_real)) {
            root = root_real;
        }
        if (!ancestor[0] || strcmp(ancestor, root) != 0) {
            fb_scan_children(best, &best_n, root, base, &scanned, 1);
        }
    }

    if (best_n == 0) {
        return 0;
    }
    fb_sort_candidates(best, best_n);
    int limit = max_suggestions < best_n ? max_suggestions : best_n;

    size_t used = 0;
    int    added = 0;
    for (int i = 0; i < limit; i++) {
        char display[PATH_MAX];
        fb_format_display(workspace_root, best[i].path, display, sizeof(display));
        if (!display[0]) {
            continue;
        }
        int n = snprintf(out + used,
                         out_sz - used,
                         "%s%s",
                         added > 0 ? ", " : "",
                         display);
        if (n < 0 || (size_t)n >= out_sz - used) {
            break;
        }
        used += (size_t)n;
        added++;
    }
    return added;
}

char*
ai_tool_feedback_path_not_found(const char* workspace_root,
                                const char* requested_path,
                                const char* base_message)
{
    const char* lead = (base_message && base_message[0]) ? base_message : "path does not exist";
    const char* req = (requested_path && requested_path[0]) ? requested_path : ".";
    char        suggestions[1024] = {0};
    int         n = ai_tool_feedback_suggest_paths(
        workspace_root, requested_path, suggestions, sizeof(suggestions), FEEDBACK_MAX_SUGGESTIONS);

    char*  msg = NULL;
    size_t cap = ai_tool_feedback_suggestions_cap(lead, req) + (n > 0 ? strlen(suggestions) : 0) + 128;
    msg = (char*)malloc(cap);
    if (!msg) {
        return strdup("path does not exist");
    }
    if (n > 0) {
        snprintf(msg,
                 cap,
                 "%s: '%s' (did you mean: %s? Verify with list_dir or search_files before retrying)",
                 lead,
                 req,
                 suggestions);
    } else {
        snprintf(msg,
                 cap,
                 "%s: '%s' (verify the path with list_dir or search_files before retrying)",
                 lead,
                 req);
    }
    return msg;
}
