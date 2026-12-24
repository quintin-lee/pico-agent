#include "services/ai/coding/worktree/coding_worktree.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void
wt_set_err(char* err_buf, size_t err_cap, const char* msg)
{
    if (err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "%s", msg ? msg : "worktree error");
    }
}

static bool
wt_trim_newline(char* s)
{
    if (!s) {
        return false;
    }
    size_t len = strlen(s);
    bool   trimmed = false;
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) {
        s[--len] = '\0';
        trimmed = true;
    }
    return trimmed;
}

static uint64_t
wt_fnv1a64(const char* s)
{
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char* p = (const unsigned char*)(s ? s : ""); *p; p++) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

static bool
wt_mkdir_p(const char* path, mode_t mode)
{
    if (!path || !path[0]) {
        return false;
    }
    char tmp[PATH_MAX];
    int  n = snprintf(tmp, sizeof(tmp), "%s", path);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        return false;
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return false;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

static bool
wt_get_pico_home(char* out, size_t cap)
{
    const char* env = getenv("PICO_AGENT_HOME");
    if (env && env[0]) {
        int n = snprintf(out, cap, "%s", env);
        return (n > 0 && (size_t)n < cap);
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        int n = snprintf(out, cap, "%s/.pico-agent", home);
        return (n > 0 && (size_t)n < cap);
    }
    return false;
}

static int
wt_git_exec_dyn(const char*        cwd,
                char* const        argv[],
                const char*        stdin_data,
                size_t             stdin_len,
                char**             out_stdout,
                size_t*            out_stdout_len,
                char*              err_buf,
                size_t             err_cap,
                size_t             max_out)
{
    int out_p[2] = {-1, -1};
    int err_p[2] = {-1, -1};
    int in_p[2] = {-1, -1};
    if (pipe(out_p) != 0 || pipe(err_p) != 0) {
        if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
        if (err_p[0] >= 0) { close(err_p[0]); close(err_p[1]); }
        return -1;
    }
    if (stdin_data && pipe(in_p) != 0) {
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        if (in_p[0] >= 0) { close(in_p[0]); close(in_p[1]); }
        return -1;
    }
    if (pid == 0) {
        if (cwd && cwd[0] && chdir(cwd) != 0) {
            _exit(127);
        }
        if (in_p[0] >= 0) {
            dup2(in_p[0], STDIN_FILENO);
            close(in_p[0]);
            close(in_p[1]);
        } else {
            int dn = open("/dev/null", O_RDONLY);
            if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
        }
        dup2(out_p[1], STDOUT_FILENO);
        dup2(err_p[1], STDERR_FILENO);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        setenv("GIT_TERMINAL_PROMPT", "0", 1);
        execvp("git", argv);
        _exit(127);
    }

    close(out_p[1]);
    close(err_p[1]);
    if (in_p[0] >= 0) {
        close(in_p[0]);
        size_t off = 0;
        while (off < stdin_len) {
            ssize_t w = write(in_p[1], stdin_data + off, stdin_len - off);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) {
                    continue;
                }
                break;
            }
            off += (size_t)w;
        }
        close(in_p[1]);
    }

    size_t cap = 4096;
    size_t len = 0;
    char*  buf = (char*)malloc(cap);
    if (!buf) {
        close(out_p[0]);
        close(err_p[0]);
        int st = 0;
        (void)waitpid(pid, &st, 0);
        return -1;
    }
    buf[0] = '\0';
    for (;;) {
        char    chunk[4096];
        ssize_t r = read(out_p[0], chunk, sizeof(chunk));
        if (r <= 0) {
            if (r < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        if (len + (size_t)r + 1 > max_out) {
            size_t take = (max_out > len + 1) ? (max_out - len - 1) : 0;
            if (take > 0) {
                if (len + take + 1 > cap) {
                    size_t ncap = len + take + 1;
                    char*  nb = (char*)realloc(buf, ncap);
                    if (!nb) {
                        break;
                    }
                    buf = nb;
                    cap = ncap;
                }
                memcpy(buf + len, chunk, take);
                len += take;
                buf[len] = '\0';
            }
            continue;
        }
        if (len + (size_t)r + 1 > cap) {
            size_t ncap = cap * 2;
            while (ncap < len + (size_t)r + 1) {
                ncap *= 2;
            }
            char* nb = (char*)realloc(buf, ncap);
            if (!nb) {
                break;
            }
            buf = nb;
            cap = ncap;
        }
        memcpy(buf + len, chunk, (size_t)r);
        len += (size_t)r;
        buf[len] = '\0';
    }
    close(out_p[0]);

    char   ebuf[1024];
    size_t elen = 0;
    ebuf[0] = '\0';
    while (elen + 1 < sizeof(ebuf)) {
        ssize_t r = read(err_p[0], ebuf + elen, sizeof(ebuf) - 1 - elen);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        elen += (size_t)r;
        ebuf[elen] = '\0';
    }
    close(err_p[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int rc = (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
    if (rc != 0 && err_buf && err_cap > 0) {
        wt_trim_newline(ebuf);
        if (ebuf[0]) {
            snprintf(err_buf, err_cap, "%s", ebuf);
        } else if (buf[0]) {
            wt_trim_newline(buf);
            snprintf(err_buf, err_cap, "%s", buf);
        } else {
            snprintf(err_buf, err_cap, "git command failed");
        }
    }
    if (out_stdout) {
        *out_stdout = buf;
    } else {
        free(buf);
    }
    if (out_stdout_len) {
        *out_stdout_len = len;
    }
    return rc;
}

static int
wt_git_exec_buf(const char* cwd, char* const argv[], char* out_buf, size_t out_cap, char* err_buf, size_t err_cap)
{
    char*  tmp = NULL;
    size_t tlen = 0;
    int    rc = wt_git_exec_dyn(cwd, argv, NULL, 0, &tmp, &tlen, err_buf, err_cap, out_cap > 0 ? out_cap : 65536);
    if (out_buf && out_cap > 0) {
        if (tmp) {
            snprintf(out_buf, out_cap, "%s", tmp);
        } else {
            out_buf[0] = '\0';
        }
    }
    free(tmp);
    return rc;
}

bool
coding_worktree_is_valid_name(const char* name)
{
    if (!name || !name[0]) {
        return false;
    }
    size_t len = strlen(name);
    if (len > 63 || name[0] == '-' || name[0] == '.') {
        return false;
    }
    if (strstr(name, "..") != NULL) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!isalnum(c) && c != '_' && c != '-' && c != '.') {
            return false;
        }
    }
    return true;
}

static bool
wt_read_first_line(const char* path, char* out, size_t cap)
{
    if (!path || !out || cap == 0) {
        return false;
    }
    FILE* f = fopen(path, "r");
    if (!f) {
        return false;
    }
    bool ok = (fgets(out, (int)cap, f) != NULL);
    fclose(f);
    if (!ok) {
        out[0] = '\0';
        return false;
    }
    wt_trim_newline(out);
    return out[0] != '\0';
}

bool
coding_worktree_resolve_verified_main_repo(const char* ws_path, char* out_main_repo, size_t cap)
{
    if (!ws_path || !ws_path[0] || !out_main_repo || cap == 0) {
        return false;
    }
    out_main_repo[0] = '\0';

    char ws_real[PATH_MAX];
    if (!realpath(ws_path, ws_real)) {
        return false;
    }
    char dot_git[PATH_MAX + 8];
    if (snprintf(dot_git, sizeof(dot_git), "%s/.git", ws_real) >= (int)sizeof(dot_git)) {
        return false;
    }
    struct stat st;
    if (lstat(dot_git, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }

    char gitdir[PATH_MAX] = {0};
    char commondir[PATH_MAX] = {0};
    if (!coding_resolve_git_dirs(ws_real, gitdir, sizeof(gitdir), commondir, sizeof(commondir))) {
        return false;
    }
    if (!gitdir[0] || !commondir[0]) {
        return false;
    }

    /* gitdir must live under <commondir>/worktrees/ */
    char expected_prefix[PATH_MAX + 16];
    int  pn = snprintf(expected_prefix, sizeof(expected_prefix), "%s/worktrees/", commondir);
    if (pn < 0 || (size_t)pn >= sizeof(expected_prefix) ||
        strncmp(gitdir, expected_prefix, (size_t)pn) != 0) {
        return false;
    }

    /* Bidirectional check: <gitdir>/gitdir must point right back to ws_real/.git */
    char back_file[PATH_MAX + 16];
    if (snprintf(back_file, sizeof(back_file), "%s/gitdir", gitdir) >= (int)sizeof(back_file)) {
        return false;
    }
    char back_path[PATH_MAX] = {0};
    if (!wt_read_first_line(back_file, back_path, sizeof(back_path))) {
        return false;
    }
    char back_abs[PATH_MAX];
    if (back_path[0] == '/') {
        snprintf(back_abs, sizeof(back_abs), "%s", back_path);
    } else {
        if (snprintf(back_abs, sizeof(back_abs), "%s/%s", gitdir, back_path) >= (int)sizeof(back_abs)) {
            return false;
        }
    }
    char back_real[PATH_MAX];
    if (!realpath(back_abs, back_real)) {
        return false;
    }
    char* slash = strrchr(back_real, '/');
    if (!slash || strcmp(slash + 1, ".git") != 0) {
        return false;
    }
    if (slash == back_real) {
        back_real[1] = '\0';
    } else {
        *slash = '\0';
    }
    if (strcmp(back_real, ws_real) != 0) {
        return false;
    }

    /* Non-bare main repo root is parent directory of commondir (<main>/.git) */
    char main_cand[PATH_MAX];
    snprintf(main_cand, sizeof(main_cand), "%s", commondir);
    char* cslash = strrchr(main_cand, '/');
    if (!cslash || strcmp(cslash + 1, ".git") != 0) {
        return false;
    }
    if (cslash == main_cand) {
        main_cand[1] = '\0';
    } else {
        *cslash = '\0';
    }
    char main_real[PATH_MAX];
    if (!realpath(main_cand, main_real)) {
        return false;
    }
    char main_dot_git[PATH_MAX + 8];
    if (snprintf(main_dot_git, sizeof(main_dot_git), "%s/.git", main_real) >= (int)sizeof(main_dot_git)) {
        return false;
    }
    struct stat mst;
    if (stat(main_dot_git, &mst) != 0) {
        return false;
    }

    int wn = snprintf(out_main_repo, cap, "%s", main_real);
    return (wn > 0 && (size_t)wn < cap);
}

bool
coding_worktree_resolve_repo_root(const char* path, char* out_main_repo, size_t cap)
{
    if (!path || !path[0] || !out_main_repo || cap == 0) {
        return false;
    }
    out_main_repo[0] = '\0';
    char   top[PATH_MAX] = {0};
    char*  argv[] = {(char*)"git", (char*)"rev-parse", (char*)"--show-toplevel", NULL};
    if (wt_git_exec_buf(path, argv, top, sizeof(top), NULL, 0) != 0) {
        return false;
    }
    wt_trim_newline(top);
    if (!top[0]) {
        return false;
    }
    char top_real[PATH_MAX];
    if (!realpath(top, top_real)) {
        return false;
    }
    if (coding_worktree_resolve_verified_main_repo(top_real, out_main_repo, cap)) {
        return true;
    }
    int n = snprintf(out_main_repo, cap, "%s", top_real);
    return (n > 0 && (size_t)n < cap);
}

static bool
wt_build_managed_dir(const char* main_repo, const char* name, char* out_dir, size_t cap)
{
    char pico_home[PATH_MAX];
    if (!wt_get_pico_home(pico_home, sizeof(pico_home))) {
        return false;
    }
    uint64_t h = wt_fnv1a64(main_repo);
    int      n = snprintf(out_dir,
                          cap,
                          "%s/worktrees/%012llx/%s",
                          pico_home,
                          (unsigned long long)(h & 0xffffffffffffULL),
                          name);
    return (n > 0 && (size_t)n < cap);
}

static void
wt_inspect_status(const char* main_repo, coding_worktree_info_t* info)
{
    if (!info || !info->path[0]) {
        return;
    }
    char*  st_out = NULL;
    size_t st_len = 0;
    char*  st_argv[] = {(char*)"git", (char*)"status", (char*)"--porcelain", NULL};
    if (wt_git_exec_dyn(info->path, st_argv, NULL, 0, &st_out, &st_len, NULL, 0, 65536) == 0 && st_out) {
        int cnt = 0;
        for (const char* p = st_out; *p; p++) {
            if (*p == '\n') {
                cnt++;
            }
        }
        if (st_len > 0 && st_out[st_len - 1] != '\n') {
            cnt++;
        }
        info->dirty_count = cnt;
        info->is_dirty = (cnt > 0);
    }
    free(st_out);

    if (!info->is_main && main_repo && main_repo[0] && info->head_commit[0]) {
        char   ab[128] = {0};
        char*  ab_argv[] = {(char*)"git",
                            (char*)"rev-list",
                            (char*)"--left-right",
                            (char*)"--count",
                            (char*)"HEAD...HEAD",
                            NULL};
        char   spec[128];
        snprintf(spec, sizeof(spec), "HEAD...%.40s", info->head_commit);
        ab_argv[4] = spec;
        if (wt_git_exec_buf(main_repo, ab_argv, ab, sizeof(ab), NULL, 0) == 0) {
            int behind = 0, ahead = 0;
            if (sscanf(ab, "%d %d", &behind, &ahead) == 2) {
                info->behind_count = behind;
                info->ahead_count = ahead;
            }
        }
    }
}

int
coding_worktree_create(const char*             base_repo,
                       const char*             name_or_null,
                       const char*             base_ref_or_null,
                       coding_worktree_info_t* out_info,
                       char*                   err_buf,
                       size_t                  err_cap)
{
    char main_repo[PATH_MAX];
    if (!coding_worktree_resolve_repo_root(base_repo && base_repo[0] ? base_repo : ".", main_repo, sizeof(main_repo))) {
        wt_set_err(err_buf, err_cap, "not inside a git repository");
        return -1;
    }

    char name[128];
    if (name_or_null && name_or_null[0]) {
        if (!coding_worktree_is_valid_name(name_or_null)) {
            wt_set_err(err_buf, err_cap, "invalid worktree name (use 1..63 chars of [a-zA-Z0-9._-], no '..')");
            return -1;
        }
        snprintf(name, sizeof(name), "%s", name_or_null);
    } else {
        unsigned int r = (unsigned int)(time(NULL) ^ (getpid() << 16));
        snprintf(name, sizeof(name), "wt-%ld-%04x", (long)time(NULL), r & 0xffffU);
    }

    char wt_dir[PATH_MAX];
    if (!wt_build_managed_dir(main_repo, name, wt_dir, sizeof(wt_dir))) {
        wt_set_err(err_buf, err_cap, "failed to resolve managed worktree directory");
        return -1;
    }

    /* Ensure parent directory exists */
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", wt_dir);
    char* slash = strrchr(parent, '/');
    if (slash) {
        *slash = '\0';
        if (!wt_mkdir_p(parent, 0700)) {
            wt_set_err(err_buf, err_cap, "failed to create worktree parent directory");
            return -1;
        }
    }

    char branch[192];
    snprintf(branch, sizeof(branch), "pico/wt/%s", name);
    const char* base_ref = (base_ref_or_null && base_ref_or_null[0]) ? base_ref_or_null : "HEAD";

    struct stat st;
    if (stat(wt_dir, &st) == 0) {
        /* If directory already exists and is a verified worktree of this repo, reuse it */
        char existing_main[PATH_MAX];
        if (coding_worktree_resolve_verified_main_repo(wt_dir, existing_main, sizeof(existing_main)) &&
            strcmp(existing_main, main_repo) == 0) {
            if (out_info) {
                memset(out_info, 0, sizeof(*out_info));
                snprintf(out_info->name, sizeof(out_info->name), "%s", name);
                snprintf(out_info->branch, sizeof(out_info->branch), "%s", branch);
                snprintf(out_info->path, sizeof(out_info->path), "%s", wt_dir);
                snprintf(out_info->base_repo, sizeof(out_info->base_repo), "%s", main_repo);
                out_info->is_managed = true;
                char* rev_argv[] = {(char*)"git", (char*)"rev-parse", (char*)"HEAD", NULL};
                (void)wt_git_exec_buf(wt_dir, rev_argv, out_info->head_commit, sizeof(out_info->head_commit), NULL, 0);
                wt_trim_newline(out_info->head_commit);
                wt_inspect_status(main_repo, out_info);
            }
            return 0;
        }
        wt_set_err(err_buf, err_cap, "worktree directory already exists and is not a valid worktree of this repo");
        return -1;
    }

    char* add_argv[] = {(char*)"git",
                        (char*)"worktree",
                        (char*)"add",
                        (char*)"-b",
                        branch,
                        wt_dir,
                        (char*)base_ref,
                        NULL};
    if (wt_git_exec_buf(main_repo, add_argv, NULL, 0, err_buf, err_cap) != 0) {
        return -1;
    }

    if (out_info) {
        memset(out_info, 0, sizeof(*out_info));
        snprintf(out_info->name, sizeof(out_info->name), "%s", name);
        snprintf(out_info->branch, sizeof(out_info->branch), "%s", branch);
        snprintf(out_info->path, sizeof(out_info->path), "%s", wt_dir);
        snprintf(out_info->base_repo, sizeof(out_info->base_repo), "%s", main_repo);
        out_info->is_managed = true;
        char* rev_argv[] = {(char*)"git", (char*)"rev-parse", (char*)"HEAD", NULL};
        (void)wt_git_exec_buf(wt_dir, rev_argv, out_info->head_commit, sizeof(out_info->head_commit), NULL, 0);
        wt_trim_newline(out_info->head_commit);
        wt_inspect_status(main_repo, out_info);
    }
    return 0;
}

int
coding_worktree_list(const char*             repo_or_wt,
                     coding_worktree_info_t* out_items,
                     size_t                  max_items,
                     size_t*                 out_count,
                     char*                   err_buf,
                     size_t                  err_cap)
{
    if (out_count) {
        *out_count = 0;
    }
    char main_repo[PATH_MAX];
    if (!coding_worktree_resolve_repo_root(repo_or_wt && repo_or_wt[0] ? repo_or_wt : ".", main_repo, sizeof(main_repo))) {
        wt_set_err(err_buf, err_cap, "not inside a git repository");
        return -1;
    }

    char*  raw = NULL;
    size_t rlen = 0;
    char*  argv[] = {(char*)"git", (char*)"worktree", (char*)"list", (char*)"--porcelain", NULL};
    if (wt_git_exec_dyn(main_repo, argv, NULL, 0, &raw, &rlen, err_buf, err_cap, 262144) != 0 || !raw) {
        free(raw);
        return -1;
    }

    size_t                 cnt = 0;
    coding_worktree_info_t cur;
    memset(&cur, 0, sizeof(cur));
    bool has_cur = false;

    char* saveptr = NULL;
    char* line = strtok_r(raw, "\n", &saveptr);
    for (;;) {
        if (!line || line[0] == '\0') {
            if (has_cur && out_items && cnt < max_items) {
                snprintf(cur.base_repo, sizeof(cur.base_repo), "%s", main_repo);
                cur.is_main = (strcmp(cur.path, main_repo) == 0);
                if (strncmp(cur.branch, "pico/wt/", 8) == 0) {
                    cur.is_managed = true;
                    snprintf(cur.name, sizeof(cur.name), "%.127s", cur.branch + 8);
                } else {
                    const char* base = strrchr(cur.path, '/');
                    snprintf(cur.name, sizeof(cur.name), "%.127s", base ? base + 1 : cur.path);
                }
                wt_inspect_status(main_repo, &cur);
                out_items[cnt++] = cur;
            }
            memset(&cur, 0, sizeof(cur));
            has_cur = false;
            if (!line) {
                break;
            }
        } else if (strncmp(line, "worktree ", 9) == 0) {
            /* Flush previous entry if porcelain omitted blank line */
            if (has_cur && out_items && cnt < max_items) {
                snprintf(cur.base_repo, sizeof(cur.base_repo), "%s", main_repo);
                cur.is_main = (strcmp(cur.path, main_repo) == 0);
                if (strncmp(cur.branch, "pico/wt/", 8) == 0) {
                    cur.is_managed = true;
                    snprintf(cur.name, sizeof(cur.name), "%.127s", cur.branch + 8);
                } else {
                    const char* base = strrchr(cur.path, '/');
                    snprintf(cur.name, sizeof(cur.name), "%.127s", base ? base + 1 : cur.path);
                }
                wt_inspect_status(main_repo, &cur);
                out_items[cnt++] = cur;
            }
            memset(&cur, 0, sizeof(cur));
            has_cur = true;
            char realp[PATH_MAX];
            if (realpath(line + 9, realp)) {
                snprintf(cur.path, sizeof(cur.path), "%s", realp);
            } else {
                snprintf(cur.path, sizeof(cur.path), "%s", line + 9);
            }
        } else if (strncmp(line, "HEAD ", 5) == 0) {
            snprintf(cur.head_commit, sizeof(cur.head_commit), "%.40s", line + 5);
        } else if (strncmp(line, "branch refs/heads/", 18) == 0) {
            snprintf(cur.branch, sizeof(cur.branch), "%s", line + 18);
        } else if (strcmp(line, "detached") == 0) {
            cur.is_detached = true;
        }
        line = strtok_r(NULL, "\n", &saveptr);
    }

    free(raw);
    if (out_count) {
        *out_count = cnt;
    }
    return 0;
}

int
coding_worktree_resolve_target(const char*             repo_or_wt,
                               const char*             name_or_path,
                               coding_worktree_info_t* out_info,
                               char*                   err_buf,
                               size_t                  err_cap)
{
    if (!name_or_path || !name_or_path[0]) {
        wt_set_err(err_buf, err_cap, "worktree name or path is required");
        return -1;
    }
    coding_worktree_info_t items[64];
    size_t                 cnt = 0;
    if (coding_worktree_list(repo_or_wt, items, 64, &cnt, err_buf, err_cap) != 0) {
        return -1;
    }
    char target_real[PATH_MAX] = {0};
    bool has_real = (realpath(name_or_path, target_real) != NULL);

    for (size_t i = 0; i < cnt; i++) {
        if (strcmp(items[i].name, name_or_path) == 0 ||
            strcmp(items[i].branch, name_or_path) == 0 ||
            strcmp(items[i].path, name_or_path) == 0 ||
            (has_real && target_real[0] && strcmp(items[i].path, target_real) == 0)) {
            if (out_info) {
                *out_info = items[i];
            }
            return 0;
        }
    }
    wt_set_err(err_buf, err_cap, "worktree not found");
    return -1;
}

static int
wt_compute_base_commit(const coding_worktree_info_t* info, char* out_base, size_t cap)
{
    char* mb_argv[] = {(char*)"git",
                       (char*)"merge-base",
                       (char*)"HEAD",
                       (char*)info->head_commit,
                       NULL};
    if (wt_git_exec_buf(info->base_repo, mb_argv, out_base, cap, NULL, 0) == 0) {
        wt_trim_newline(out_base);
        if (out_base[0]) {
            return 0;
        }
    }
    snprintf(out_base, cap, "HEAD");
    return 0;
}

int
coding_worktree_diff(const char* repo_or_wt,
                     const char* name_or_path,
                     char**      out_diff,
                     char**      out_stat,
                     char*       err_buf,
                     size_t      err_cap)
{
    coding_worktree_info_t info;
    if (coding_worktree_resolve_target(repo_or_wt, name_or_path, &info, err_buf, err_cap) != 0) {
        return -1;
    }
    char base_ref[64] = "HEAD";
    (void)wt_compute_base_commit(&info, base_ref, sizeof(base_ref));

    if (out_diff) {
        *out_diff = NULL;
        char* d_argv[] = {(char*)"git", (char*)"diff", base_ref, NULL};
        if (wt_git_exec_dyn(info.path, d_argv, NULL, 0, out_diff, NULL, err_buf, err_cap, 2 * 1024 * 1024) != 0) {
            return -1;
        }
    }
    if (out_stat) {
        *out_stat = NULL;
        char* s_argv[] = {(char*)"git", (char*)"diff", (char*)"--stat", base_ref, NULL};
        if (wt_git_exec_dyn(info.path, s_argv, NULL, 0, out_stat, NULL, NULL, 0, 131072) != 0) {
            free(*out_stat);
            *out_stat = strdup("");
        }
    }
    return 0;
}

int
coding_worktree_apply(const char* repo_or_wt,
                      const char* name_or_path,
                      bool        dry_run,
                      char*       err_buf,
                      size_t      err_cap)
{
    coding_worktree_info_t info;
    if (coding_worktree_resolve_target(repo_or_wt, name_or_path, &info, err_buf, err_cap) != 0) {
        return -1;
    }
    if (info.is_main) {
        wt_set_err(err_buf, err_cap, "cannot apply main worktree onto itself");
        return -1;
    }
    char   base_ref[64] = "HEAD";
    (void)wt_compute_base_commit(&info, base_ref, sizeof(base_ref));
    char*  patch = NULL;
    size_t patch_len = 0;
    char*  d_argv[] = {(char*)"git", (char*)"diff", (char*)"--binary", base_ref, NULL};
    if (wt_git_exec_dyn(info.path, d_argv, NULL, 0, &patch, &patch_len, err_buf, err_cap, 8 * 1024 * 1024) != 0) {
        free(patch);
        return -1;
    }
    if (patch_len == 0) {
        free(patch);
        wt_set_err(err_buf, err_cap, "no tracked changes to apply");
        return -1;
    }
    char* chk_argv[] = {(char*)"git", (char*)"apply", (char*)"--check", (char*)"-", NULL};
    if (wt_git_exec_dyn(info.base_repo, chk_argv, patch, patch_len, NULL, NULL, err_buf, err_cap, 4096) != 0) {
        free(patch);
        return -1;
    }
    if (!dry_run) {
        char* ap_argv[] = {(char*)"git", (char*)"apply", (char*)"-", NULL};
        if (wt_git_exec_dyn(info.base_repo, ap_argv, patch, patch_len, NULL, NULL, err_buf, err_cap, 4096) != 0) {
            free(patch);
            return -1;
        }
    }
    free(patch);
    return 0;
}

int
coding_worktree_merge(const char* repo_or_wt,
                      const char* name_or_path,
                      bool        squash,
                      const char* commit_msg_or_null,
                      bool        delete_after,
                      char*       err_buf,
                      size_t      err_cap)
{
    coding_worktree_info_t info;
    if (coding_worktree_resolve_target(repo_or_wt, name_or_path, &info, err_buf, err_cap) != 0) {
        return -1;
    }
    if (info.is_main) {
        wt_set_err(err_buf, err_cap, "cannot merge main worktree into itself");
        return -1;
    }
    if (!info.branch[0]) {
        wt_set_err(err_buf, err_cap, "cannot merge detached worktree; create a branch or use apply");
        return -1;
    }
    char* main_st = NULL;
    char* st_chk[] = {(char*)"git", (char*)"status", (char*)"--porcelain", (char*)"-uno", NULL};
    if (wt_git_exec_dyn(info.base_repo, st_chk, NULL, 0, &main_st, NULL, err_buf, err_cap, 4096) != 0) {
        free(main_st);
        return -1;
    }
    bool main_dirty = (main_st && main_st[0] != '\0');
    free(main_st);
    if (main_dirty) {
        wt_set_err(err_buf, err_cap, "main repository has uncommitted tracked changes; commit or stash first");
        return -1;
    }

    /* Commit dirty worktree changes on its branch first */
    if (info.is_dirty) {
        char* add_argv[] = {(char*)"git", (char*)"add", (char*)"-A", NULL};
        if (wt_git_exec_buf(info.path, add_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
        char cmsg[256];
        snprintf(cmsg,
                 sizeof(cmsg),
                 "%s",
                 (commit_msg_or_null && commit_msg_or_null[0]) ? commit_msg_or_null
                                                               : "chore(worktree): save changes");
        char* cm_argv[] = {(char*)"git", (char*)"commit", (char*)"-m", cmsg, NULL};
        if (wt_git_exec_buf(info.path, cm_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
    }

    char mmsg[256];
    snprintf(mmsg,
             sizeof(mmsg),
             "%s",
             (commit_msg_or_null && commit_msg_or_null[0]) ? commit_msg_or_null
                                                           : "merge worktree changes");
    if (squash) {
        char* mg_argv[] = {(char*)"git", (char*)"merge", (char*)"--squash", info.branch, NULL};
        if (wt_git_exec_buf(info.base_repo, mg_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
        char* cm_argv[] = {(char*)"git", (char*)"commit", (char*)"-m", mmsg, NULL};
        if (wt_git_exec_buf(info.base_repo, cm_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
    } else {
        char* mg_argv[] = {(char*)"git", (char*)"merge", (char*)"--no-ff", (char*)"-m", mmsg, info.branch, NULL};
        if (wt_git_exec_buf(info.base_repo, mg_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
    }

    if (delete_after) {
        (void)coding_worktree_remove(info.base_repo, info.path, true, true, NULL, 0);
    }
    return 0;
}

int
coding_worktree_remove(const char* repo_or_wt,
                       const char* name_or_path,
                       bool        force,
                       bool        delete_branch,
                       char*       err_buf,
                       size_t      err_cap)
{
    coding_worktree_info_t info;
    if (coding_worktree_resolve_target(repo_or_wt, name_or_path, &info, err_buf, err_cap) != 0) {
        return -1;
    }
    if (info.is_main) {
        wt_set_err(err_buf, err_cap, "refusing to remove main repository worktree");
        return -1;
    }
    if (force) {
        char* rm_argv[] = {(char*)"git", (char*)"worktree", (char*)"remove", (char*)"--force", info.path, NULL};
        if (wt_git_exec_buf(info.base_repo, rm_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
    } else {
        char* rm_argv[] = {(char*)"git", (char*)"worktree", (char*)"remove", info.path, NULL};
        if (wt_git_exec_buf(info.base_repo, rm_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
    }
    if (delete_branch && info.branch[0]) {
        char* br_argv[] = {(char*)"git",
                           (char*)"branch",
                           force ? (char*)"-D" : (char*)"-d",
                           info.branch,
                           NULL};
        (void)wt_git_exec_buf(info.base_repo, br_argv, NULL, 0, NULL, 0);
    }
    return 0;
}

int
coding_worktree_clean(const char* repo_or_wt,
                      bool        include_dirty,
                      size_t*     out_removed,
                      char*       err_buf,
                      size_t      err_cap)
{
    if (out_removed) {
        *out_removed = 0;
    }
    coding_worktree_info_t items[64];
    size_t                 cnt = 0;
    if (coding_worktree_list(repo_or_wt, items, 64, &cnt, err_buf, err_cap) != 0) {
        return -1;
    }
    size_t removed = 0;
    char   main_repo[PATH_MAX] = {0};
    for (size_t i = 0; i < cnt; i++) {
        if (!main_repo[0] && items[i].base_repo[0]) {
            snprintf(main_repo, sizeof(main_repo), "%s", items[i].base_repo);
        }
        if (items[i].is_main || !items[i].is_managed) {
            continue;
        }
        if (items[i].is_dirty && !include_dirty) {
            continue;
        }
        if (coding_worktree_remove(items[i].base_repo, items[i].path, include_dirty, true, NULL, 0) == 0) {
            removed++;
        }
    }
    if (main_repo[0]) {
        char* p_argv[] = {(char*)"git", (char*)"worktree", (char*)"prune", NULL};
        (void)wt_git_exec_buf(main_repo, p_argv, NULL, 0, NULL, 0);
    }
    if (out_removed) {
        *out_removed = removed;
    }
    return 0;
}
