#include "cli/session/coding_session_files_priv.h"
#include "cli/session/coding_session_priv.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char*
strcasestr_local(const char* hay, const char* needle)
{
    if (!hay || !needle) {
        return NULL;
    }
    if (!needle[0]) {
        return hay;
    }
    size_t nlen = strlen(needle);
    for (const char* p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) {
            return p;
        }
    }
    return NULL;
}

/* -------------------------------------------------------------------------- */
/* Minimal .gitignore support for the walk fallback                             */
/* -------------------------------------------------------------------------- */

/* The rg path honors .gitignore natively; the walk fallback (used when rg is
 * unavailable) must honor it too, or the same workspace yields different file
 * lists depending on the host toolchain. This is a deliberately small subset:
 * per-directory patterns, "*", "?", "**", leading "/", trailing "/", "!"
 * negation, and "#" comments — enough for real-world repos without pulling in
 * a full gitignore engine. Patterns are matched against the path relative to
 * the directory that owns the .gitignore. */

#define FILES_GI_MAX_PATTERNS 64
#define FILES_GI_MAX_DEPTH    8

typedef struct {
    char pat[256];
    bool negated;
} gi_pattern_t;

typedef struct {
    gi_pattern_t pats[FILES_GI_MAX_PATTERNS];
    size_t       count;
    bool         active;
} gi_file_t;

static bool
gi_pattern_matches(const gi_pattern_t* gp, const char* rel)
{
    /* Strip a trailing "/" from the pattern: directory-only semantics are
     * approximated by basename matching (a trailing slash means "this
     * directory and everything under it", which a suffix match on the
     * directory name covers for our candidate files). */
    char pat[256];
    snprintf(pat, sizeof(pat), "%s", gp->pat);
    size_t plen = strlen(pat);
    if (plen > 0 && pat[plen - 1] == '/') {
        pat[plen - 1] = '\0';
        plen--;
    }
    if (plen == 0) {
        return false;
    }
    /* "**" anywhere: match any number of path segments. */
    if (strstr(pat, "**") != NULL) {
        /* Simplified: a leading double-star matches "x" at any depth; a
         * trailing double-star matches everything under "a". */
        const char* star = strstr(pat, "**");
        if (star == pat) {
            const char* tail = star + 2;
            while (*tail == '/') {
                tail++;
            }
            const char* base = strrchr(rel, '/');
            base = base ? (base + 1) : rel;
            return fnmatch(tail, base, 0) == 0 || strstr(rel, tail) != NULL;
        }
        char prefix[256];
        size_t hlen = (size_t)(star - pat);
        if (hlen >= sizeof(prefix)) {
            return false;
        }
        memcpy(prefix, pat, hlen);
        prefix[hlen] = '\0';
        while (hlen > 0 && prefix[hlen - 1] == '/') {
            prefix[--hlen] = '\0';
        }
        return strncmp(rel, prefix, hlen) == 0 && rel[hlen] == '/';
    }
    /* Leading "/" anchors the pattern to the ignore file's directory. */
    bool anchored = (pat[0] == '/');
    const char* pm = anchored ? (pat + 1) : pat;
    if (!anchored && strchr(pm, '/') == NULL) {
        /* Bare name: match any path segment (basename or any directory). */
        const char* base = strrchr(rel, '/');
        base = base ? (base + 1) : rel;
        if (fnmatch(pm, base, 0) == 0) {
            return true;
        }
        for (const char* seg = rel; *seg; ) {
            const char* nxt = strchr(seg, '/');
            size_t      len = nxt ? (size_t)(nxt - seg) : strlen(seg);
            char        comp[256];
            if (len >= sizeof(comp)) {
                break;
            }
            memcpy(comp, seg, len);
            comp[len] = '\0';
            if (fnmatch(pm, comp, 0) == 0) {
                return true;
            }
            if (!nxt) {
                break;
            }
            seg = nxt + 1;
        }
        return false;
    }
    return fnmatch(pm, rel, 0) == 0 || fnmatch(pm, rel, FNM_PATHNAME) == 0;
}

static bool
gi_file_is_ignored(const gi_file_t* stack, size_t depth, const char* rel)
{
    /* Later (deeper) ignore files win; within one file, the last matching
     * pattern wins (negation support). */
    bool ignored = false;
    for (size_t d = 0; d < depth; d++) {
        const gi_file_t* gf = &stack[d];
        for (size_t i = 0; i < gf->count; i++) {
            if (gi_pattern_matches(&gf->pats[i], rel)) {
                ignored = !gf->pats[i].negated;
            }
        }
    }
    return ignored;
}

static bool
load_gitignore_file(const char* path, gi_file_t* out)
{
    memset(out, 0, sizeof(*out));
    FILE* fp = fopen(path, "r");
    if (!fp) {
        return false;
    }
    out->active = true;
    char line[512];
    while (fgets(line, sizeof(line), fp) && out->count < FILES_GI_MAX_PATTERNS) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        /* Skip blanks, comments, and whitespace-prefixed (escaped) lines. */
        if (len == 0 || line[0] == '#' || line[0] == ' ' || line[0] == '\t') {
            continue;
        }
        gi_pattern_t* gp = &out->pats[out->count];
        gp->negated = (line[0] == '!');
        const char* pat = gp->negated ? (line + 1) : line;
        if (!pat[0]) {
            continue;
        }
        /* Patterns longer than the slot are skipped rather than truncated:
         * a half-pattern could match the wrong files. */
        if (strlen(pat) >= sizeof(gp->pat)) {
            continue;
        }
        snprintf(gp->pat, sizeof(gp->pat), "%s", pat);
        out->count++;
    }
    fclose(fp);
    return true;
}

static bool
should_skip_scan_dir(const char* name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
           strcmp(name, ".git") == 0 || strcmp(name, "node_modules") == 0 ||
           strcmp(name, "build") == 0 || strcmp(name, "target") == 0 ||
           strcmp(name, ".cache") == 0 || strcmp(name, "dist") == 0;
}

typedef struct {
    char* path;
    int   score;
} file_cand_t;

static int
cmp_file_cand(const void* a, const void* b)
{
    const file_cand_t* ca = (const file_cand_t*)a;
    const file_cand_t* cb = (const file_cand_t*)b;
    if (ca->score != cb->score) {
        return ca->score - cb->score;
    }
    size_t la = strlen(ca->path);
    size_t lb = strlen(cb->path);
    if (la != lb) {
        return (la < lb) ? -1 : 1;
    }
    return strcmp(ca->path, cb->path);
}

/* Case-insensitive fuzzy subsequence score; returns -1 if query is not a subsequence. */
static int
fuzzy_subseq_score(const char* rel, const char* query)
{
    size_t qi = 0;
    int    score = 30;
    int    prev_idx = -1;
    for (int ri = 0; rel[ri] && query[qi]; ri++) {
        if (tolower((unsigned char)rel[ri]) == tolower((unsigned char)query[qi])) {
            if (prev_idx >= 0) {
                int gap = ri - prev_idx - 1;
                score += (gap < 8 ? gap : 8);
            } else {
                score += (ri < 12 ? ri : 12);
            }
            if (ri == 0 || rel[ri - 1] == '/' || rel[ri - 1] == '_' || rel[ri - 1] == '-' ||
                rel[ri - 1] == '.') {
                score -= 2;
            }
            prev_idx = ri;
            qi++;
        }
    }
    return query[qi] == '\0' ? (score < 21 ? 21 : score) : -1;
}

static int
score_file_match(const char* rel, const char* base, const char* query)
{
    if (!query || !query[0]) {
        return 0;
    }
    size_t qlen = strlen(query);
    if (strncasecmp(rel, query, qlen) == 0) {
        return 0;
    }
    if (strncasecmp(base, query, qlen) == 0) {
        return 10;
    }
    if (strcasestr_local(rel, query) != NULL) {
        return 20;
    }
    return fuzzy_subseq_score(rel, query);
}

static bool
push_file_cand(file_cand_t** cands, size_t* count, size_t* cap, const char* rel, int score)
{
    if (*count >= *cap) {
        size_t       ncap = (*cap == 0) ? 64 : (*cap * 2);
        file_cand_t* nc = (file_cand_t*)realloc(*cands, ncap * sizeof(file_cand_t));
        if (!nc) {
            return false;
        }
        *cands = nc;
        *cap = ncap;
    }
    (*cands)[*count].path = strdup(rel);
    if (!(*cands)[*count].path) {
        return false;
    }
    (*cands)[*count].score = score;
    (*count)++;
    return true;
}

static bool
scan_files_rg(const char*   root_real,
              const char*   query,
              file_cand_t** cands,
              size_t*       count,
              size_t*       cap,
              size_t        hard_limit)
{
    int pfd[2];
    if (pipe(pfd) != 0) {
        return false;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }
    if (pid == 0) {
        close(pfd[0]);
        if (chdir(root_real) != 0) {
            _exit(127);
        }
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char* const argv[] = {
            (char*)"rg",
            (char*)"--files",
            (char*)"--no-ignore-global",
            (char*)"--color=never",
            NULL
        };
        execvp("rg", argv);
        _exit(127);
    }
    close(pfd[1]);
    FILE* fp = fdopen(pfd[0], "r");
    if (!fp) {
        close(pfd[0]);
        int st = 0;
        waitpid(pid, &st, 0);
        return false;
    }
    char*   line = NULL;
    size_t  lcap = 0;
    ssize_t n;
    while (*count < hard_limit && (n = getline(&line, &lcap, fp)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0) {
            continue;
        }
        const char* rel = line;
        if (rel[0] == '.' && rel[1] == '/') {
            rel += 2;
        }
        const char* base = strrchr(rel, '/');
        base = base ? (base + 1) : rel;
        int score = score_file_match(rel, base, query);
        if (score < 0) {
            continue;
        }
        if (!push_file_cand(cands, count, cap, rel, score)) {
            break;
        }
    }
    free(line);
    fclose(fp);
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) {
        return false;
    }
    if (!WIFEXITED(st)) {
        return false;
    }
    int code = WEXITSTATUS(st);
    /* rg returns 0 on matches, 1 on no files found, 127 if rg missing */
    return code == 0 || code == 1;
}

static void
scan_files_walk(const char*   root_real,
                const char*   dir_path,
                int           depth,
                const char*   query,
                file_cand_t** cands,
                size_t*       count,
                size_t*       cap,
                size_t        hard_limit,
                gi_file_t*    gi_stack,
                size_t        gi_depth)
{
    if (depth > 6 || *count >= hard_limit) {
        return;
    }
    /* Load this directory's .gitignore (if any) and push it onto the stack
     * for the whole subtree below it. The previous version kept local_gi in
     * a function local and passed only (gi_stack, gi_depth) to the recursion,
     * so a subdirectory's own .gitignore never reached its descendants —
     * ignored files deep in the tree leaked into results. */
    bool have_local = false;
    if (gi_depth < FILES_GI_MAX_DEPTH) {
        char gi_path[PATH_MAX];
        if (snprintf(gi_path, sizeof(gi_path), "%s/.gitignore", dir_path) < (int)sizeof(gi_path)) {
            have_local = load_gitignore_file(gi_path, &gi_stack[gi_depth]);
            if (have_local) {
                gi_depth++;
            }
        }
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL && *count < hard_limit) {
        if (should_skip_scan_dir(ent->d_name)) {
            continue;
        }
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name) >= (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (lstat(full, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            /* The current directory's .gitignore is already on the stack
             * (pushed above, gi_depth already advanced), so the subtree just
             * inherits (gi_stack, gi_depth) unchanged. */
            scan_files_walk(root_real,
                            full,
                            depth + 1,
                            query,
                            cands,
                            count,
                            cap,
                            hard_limit,
                            gi_stack,
                            gi_depth);
            continue;
        }
        if (!S_ISREG(st.st_mode)) {
            continue;
        }
        const char* rel = coding_session_files_priv_rel_from_root(root_real, full);
        /* Apply the ignore stack (relative to the workspace root) before
         * scoring: ignored files must not appear in the list at all. */
        if (gi_depth > 0 && gi_file_is_ignored(gi_stack, gi_depth, rel)) {
            continue;
        }
        int score = score_file_match(rel, ent->d_name, query);
        if (score < 0) {
            continue;
        }
        if (!push_file_cand(cands, count, cap, rel, score)) {
            break;
        }
    }
    closedir(d);
}

size_t
pico_cli_find_workspace_files(const char* workspace_root,
                              const char* query,
                              char**      out_paths,
                              size_t      max_results)
{
    if (!workspace_root || !workspace_root[0] || !out_paths || max_results == 0) {
        return 0;
    }
    char root_real[PATH_MAX];
    if (!realpath(workspace_root, root_real)) {
        return 0;
    }
    file_cand_t* cands = NULL;
    size_t       cnt = 0;
    size_t       cap = 0;
    if (!scan_files_rg(root_real, query, &cands, &cnt, &cap, 2000)) {
        for (size_t i = 0; i < cnt; i++) {
            free(cands[i].path);
        }
        cnt = 0;
        gi_file_t root_gi[FILES_GI_MAX_DEPTH];
        scan_files_walk(
            root_real, root_real, 1, query, &cands, &cnt, &cap, 2000, root_gi, 0);
    }
    if (cnt > 1) {
        qsort(cands, cnt, sizeof(file_cand_t), cmp_file_cand);
    }
    size_t take = cnt < max_results ? cnt : max_results;
    for (size_t i = 0; i < take; i++) {
        out_paths[i] = cands[i].path;
    }
    for (size_t i = take; i < cnt; i++) {
        free(cands[i].path);
    }
    free(cands);
    return take;
}
