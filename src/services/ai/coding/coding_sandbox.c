#include "services/ai/coding/coding_sandbox.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#if defined(__has_include) && __has_include(<linux/landlock.h>)
#include <linux/landlock.h>
#define PICO_HAVE_LINUX_LANDLOCK 1
#endif
#endif

#define CODING_SHELL_DEFAULT_TIMEOUT_MS 30000
#define CODING_SHELL_MAX_TIMEOUT_MS 300000
#define CODING_SHELL_INLINE_LIMIT 16384
#define CODING_SHELL_HEAD_KEEP 8192
#define CODING_SHELL_TAIL_KEEP 8192

void
coding_shell_result_free(coding_shell_result_t* res)
{
    if (!res) {
        return;
    }
    free(res->stdout_buf);
    free(res->stderr_buf);
    res->stdout_buf = NULL;
    res->stderr_buf = NULL;
}

bool
coding_path_is_within(const char* canonical_root, const char* candidate)
{
    if (!canonical_root || !canonical_root[0] || !candidate || !candidate[0]) {
        return false;
    }
    size_t rlen = strlen(canonical_root);
    if (rlen == 1 && canonical_root[0] == '/') {
        return candidate[0] == '/';
    }
    if (strncmp(candidate, canonical_root, rlen) != 0) {
        return false;
    }
    return candidate[rlen] == '\0' || candidate[rlen] == '/';
}

static bool
resolve_git_dir_for_root(const char* root_real,
                         char*       out_gitdir,
                         size_t      gitdir_cap,
                         char*       out_commondir,
                         size_t      common_cap)
{
    if (out_gitdir && gitdir_cap > 0) {
        out_gitdir[0] = '\0';
    }
    if (out_commondir && common_cap > 0) {
        out_commondir[0] = '\0';
    }
    if (!root_real || !root_real[0] || !out_gitdir || gitdir_cap == 0) {
        return false;
    }

    char dotgit[PATH_MAX + 16];
    if (snprintf(dotgit, sizeof(dotgit), "%s/.git", root_real) >= (int)sizeof(dotgit)) {
        return false;
    }
    struct stat st;
    if (stat(dotgit, &st) != 0) {
        return false;
    }
    if (S_ISDIR(st.st_mode)) {
        if (strlen(dotgit) >= gitdir_cap) {
            return false;
        }
        snprintf(out_gitdir, gitdir_cap, "%s", dotgit);
        return true;
    }
    if (!S_ISREG(st.st_mode)) {
        return false;
    }

    FILE* fp = fopen(dotgit, "rb");
    if (!fp) {
        return false;
    }
    char line[PATH_MAX + 32];
    bool found = false;
    if (fgets(line, sizeof(line), fp) && strncmp(line, "gitdir:", 7) == 0) {
        char* p = line + 7;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        size_t len = strlen(p);
        while (len > 0 && (p[len - 1] == '\n' || p[len - 1] == '\r' || p[len - 1] == ' ' ||
                           p[len - 1] == '\t')) {
            p[--len] = '\0';
        }
        if (p[0]) {
            char joined[PATH_MAX];
            if (p[0] == '/') {
                snprintf(joined, sizeof(joined), "%s", p);
            } else {
                snprintf(joined, sizeof(joined), "%s/%s", root_real, p);
            }
            char real_gd[PATH_MAX];
            if (realpath(joined, real_gd)) {
                snprintf(out_gitdir, gitdir_cap, "%s", real_gd);
            } else {
                snprintf(out_gitdir, gitdir_cap, "%s", joined);
            }
            found = true;
        }
    }
    fclose(fp);

    if (found && out_commondir && common_cap > 0) {
        char cm_file[PATH_MAX + 32];
        if (snprintf(cm_file, sizeof(cm_file), "%s/commondir", out_gitdir) < (int)sizeof(cm_file)) {
            FILE* cfp = fopen(cm_file, "rb");
            if (cfp) {
                char cline[PATH_MAX];
                if (fgets(cline, sizeof(cline), cfp)) {
                    size_t clen = strlen(cline);
                    while (clen > 0 &&
                           (cline[clen - 1] == '\n' || cline[clen - 1] == '\r' ||
                            cline[clen - 1] == ' ' || cline[clen - 1] == '\t')) {
                        cline[--clen] = '\0';
                    }
                    if (cline[0]) {
                        char joined_c[PATH_MAX];
                        if (cline[0] == '/') {
                            snprintf(joined_c, sizeof(joined_c), "%s", cline);
                        } else {
                            snprintf(joined_c, sizeof(joined_c), "%s/%s", out_gitdir, cline);
                        }
                        char real_c[PATH_MAX];
                        if (realpath(joined_c, real_c)) {
                            snprintf(out_commondir, common_cap, "%s", real_c);
                        } else {
                            snprintf(out_commondir, common_cap, "%s", joined_c);
                        }
                    }
                }
                fclose(cfp);
            }
        }
    }
    return found;
}

static bool
is_protected_within_gitdir(const char* gitdir, const char* resolved)
{
    if (!gitdir || !gitdir[0] || !coding_path_is_within(gitdir, resolved)) {
        return false;
    }
    size_t      glen = strlen(gitdir);
    const char* rel = resolved + glen;
    if (rel[0] == '/') {
        rel++;
    }
    static const char* const k_sub[] = {"hooks", "config", "objects", "HEAD"};
    for (size_t i = 0; i < sizeof(k_sub) / sizeof(k_sub[0]); i++) {
        size_t plen = strlen(k_sub[i]);
        if (strncmp(rel, k_sub[i], plen) == 0 && (rel[plen] == '\0' || rel[plen] == '/')) {
            return true;
        }
    }
    return false;
}

static bool
is_protected_git_path(const char* canonical_root, const char* resolved)
{
    if (coding_path_is_within(canonical_root, resolved)) {
        size_t      rlen = strlen(canonical_root);
        const char* rel = resolved + rlen;
        if (rel[0] == '/') {
            rel++;
        }
        /* Protect .git worktree pointer file itself */
        if (strcmp(rel, ".git") == 0) {
            return true;
        }
        static const char* const k_protected[] = {
            ".git/hooks",
            ".git/config",
            ".git/objects",
            ".git/HEAD",
        };
        for (size_t i = 0; i < sizeof(k_protected) / sizeof(k_protected[0]); i++) {
            size_t plen = strlen(k_protected[i]);
            if (strncmp(rel, k_protected[i], plen) == 0 &&
                (rel[plen] == '\0' || rel[plen] == '/')) {
                return true;
            }
        }
    }
    /* Also protect resolved worktree gitdir and commondir metadata */
    char gitdir[PATH_MAX];
    char commondir[PATH_MAX];
    if (resolve_git_dir_for_root(
            canonical_root, gitdir, sizeof(gitdir), commondir, sizeof(commondir))) {
        if (is_protected_within_gitdir(gitdir, resolved) ||
            (commondir[0] && is_protected_within_gitdir(commondir, resolved))) {
            return true;
        }
    }
    return false;
}

static size_t
canonicalize_extra_dirs(const char* const* extra_dirs,
                        size_t             extra_count,
                        char               out_real[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX])
{
    if (!extra_dirs || extra_count == 0) {
        return 0;
    }
    size_t n = 0;
    for (size_t i = 0; i < extra_count && n < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        if (!extra_dirs[i] || !extra_dirs[i][0]) {
            continue;
        }
        char resolved[PATH_MAX];
        if (realpath(extra_dirs[i], resolved) != NULL) {
            bool dup = false;
            for (size_t j = 0; j < n; j++) {
                if (strcmp(out_real[j], resolved) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                snprintf(out_real[n], PATH_MAX, "%s", resolved);
                n++;
            }
        }
    }
    return n;
}

static bool
has_dotdot_segment(const char* rel)
{
    if (!rel) {
        return false;
    }
    const char* p = rel;
    while (*p) {
        while (*p == '/') {
            p++;
        }
        const char* start = p;
        while (*p && *p != '/') {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            return true;
        }
    }
    return false;
}

static void
set_err(char* buf, size_t cap, const char* msg)
{
    if (buf && cap > 0) {
        snprintf(buf, cap, "%s", msg ? msg : "error");
    }
}

int
coding_resolve_path_ex(const char*        workspace_root,
                       const char* const* extra_writable_dirs,
                       size_t             extra_writable_dir_count,
                       const char*        input_path,
                       bool               for_write,
                       bool               allow_outside_read,
                       bool               allow_protected_git_write,
                       char*              out_path,
                       size_t             out_cap,
                       char*              err_buf,
                       size_t             err_cap)
{
    if (!workspace_root || !workspace_root[0] || !out_path || out_cap < 2) {
        set_err(err_buf, err_cap, "workspace_root is not configured");
        return -1;
    }

    char root_real[PATH_MAX];
    if (!realpath(workspace_root, root_real)) {
        set_err(err_buf, err_cap, "workspace_root does not exist");
        return -1;
    }

    const char* rel_input = (input_path && input_path[0]) ? input_path : ".";
    char        joined[PATH_MAX];
    if (rel_input[0] == '/') {
        if (snprintf(joined, sizeof(joined), "%s", rel_input) >= (int)sizeof(joined)) {
            set_err(err_buf, err_cap, "path too long");
            return -1;
        }
    } else {
        if (strcmp(root_real, "/") == 0) {
            if (snprintf(joined, sizeof(joined), "/%s", rel_input) >= (int)sizeof(joined)) {
                set_err(err_buf, err_cap, "path too long");
                return -1;
            }
        } else {
            if (snprintf(joined, sizeof(joined), "%s/%s", root_real, rel_input) >=
                (int)sizeof(joined)) {
                set_err(err_buf, err_cap, "path too long");
                return -1;
            }
        }
    }

    char resolved[PATH_MAX];
    if (realpath(joined, resolved) == NULL) {
        /* Target may not exist yet: canonicalize nearest existing ancestor. */
        if (has_dotdot_segment(rel_input)) {
            set_err(err_buf, err_cap, "path traversal ('..') denied for non-existent path");
            return -1;
        }
        char ancestor[PATH_MAX];
        char tail[PATH_MAX];
        snprintf(ancestor, sizeof(ancestor), "%s", joined);
        tail[0] = '\0';

        char ancestor_real[PATH_MAX];
        bool found = false;
        for (;;) {
            if (realpath(ancestor, ancestor_real) != NULL) {
                found = true;
                break;
            }
            char* slash = strrchr(ancestor, '/');
            if (!slash) {
                break;
            }
            const char* seg = slash + 1;
            if (seg[0] != '\0') {
                char next_tail[PATH_MAX];
                if (tail[0] != '\0') {
                    if (snprintf(next_tail, sizeof(next_tail), "%s/%s", seg, tail) >=
                        (int)sizeof(next_tail)) {
                        set_err(err_buf, err_cap, "path too long");
                        return -1;
                    }
                } else {
                    snprintf(next_tail, sizeof(next_tail), "%s", seg);
                }
                snprintf(tail, sizeof(tail), "%s", next_tail);
            }
            if (slash == ancestor) {
                slash[1] = '\0';
                if (realpath(ancestor, ancestor_real) != NULL) {
                    found = true;
                }
                break;
            }
            *slash = '\0';
        }
        if (!found) {
            set_err(err_buf, err_cap, "cannot resolve path ancestor");
            return -1;
        }
        if (tail[0] == '\0') {
            snprintf(resolved, sizeof(resolved), "%s", ancestor_real);
        } else if (strcmp(ancestor_real, "/") == 0) {
            if (snprintf(resolved, sizeof(resolved), "/%s", tail) >= (int)sizeof(resolved)) {
                set_err(err_buf, err_cap, "path too long");
                return -1;
            }
        } else {
            if (snprintf(resolved, sizeof(resolved), "%s/%s", ancestor_real, tail) >=
                (int)sizeof(resolved)) {
                set_err(err_buf, err_cap, "path too long");
                return -1;
            }
        }
    }

    char   extra_real[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t extra_n = canonicalize_extra_dirs(extra_writable_dirs, extra_writable_dir_count, extra_real);

    bool in_workspace = coding_path_is_within(root_real, resolved);
    bool in_extra = false;
    for (size_t i = 0; i < extra_n; i++) {
        if (coding_path_is_within(extra_real[i], resolved)) {
            in_extra = true;
            break;
        }
    }

    if (for_write) {
        if (!in_workspace && !in_extra) {
            set_err(err_buf, err_cap, "write path escapes workspace_root");
            return -1;
        }
        if (!allow_protected_git_write) {
            bool protected_git = is_protected_git_path(root_real, resolved);
            if (!protected_git) {
                for (size_t i = 0; i < extra_n; i++) {
                    if (is_protected_git_path(extra_real[i], resolved)) {
                        protected_git = true;
                        break;
                    }
                }
            }
            if (protected_git) {
                set_err(err_buf, err_cap, "write to protected .git metadata is blocked");
                return -1;
            }
        }
    } else if (!allow_outside_read && !in_workspace && !in_extra) {
        set_err(err_buf, err_cap, "read path escapes workspace_root");
        return -1;
    }

    if (strlen(resolved) >= out_cap) {
        set_err(err_buf, err_cap, "resolved path exceeds buffer capacity");
        return -1;
    }
    snprintf(out_path, out_cap, "%s", resolved);
    return 0;
}

int
coding_resolve_path(const char* workspace_root,
                    const char* input_path,
                    bool        for_write,
                    bool        allow_outside_read,
                    bool        allow_protected_git_write,
                    char*       out_path,
                    size_t      out_cap,
                    char*       err_buf,
                    size_t      err_cap)
{
    return coding_resolve_path_ex(workspace_root,
                                  NULL,
                                  0,
                                  input_path,
                                  for_write,
                                  allow_outside_read,
                                  allow_protected_git_write,
                                  out_path,
                                  out_cap,
                                  err_buf,
                                  err_cap);
}

static pthread_once_t s_bwrap_once = PTHREAD_ONCE_INIT;
static bool           s_bwrap_ok = false;
static bool           s_bwrap_unshare_pid = false;
static bool           s_bwrap_cap_drop = false;

static bool
run_bwrap_probe(bool with_unshare_pid, bool with_cap_drop)
{
    pid_t pid = fork();
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        const char* argv[16];
        int         idx = 0;
        argv[idx++] = "bwrap";
        argv[idx++] = "--ro-bind";
        argv[idx++] = "/";
        argv[idx++] = "/";
        if (with_unshare_pid) {
            argv[idx++] = "--dev";
            argv[idx++] = "/dev";
            argv[idx++] = "--proc";
            argv[idx++] = "/proc";
            argv[idx++] = "--unshare-pid";
        }
        if (with_cap_drop) {
            argv[idx++] = "--cap-drop";
            argv[idx++] = "ALL";
        }
        argv[idx++] = "--";
        argv[idx++] = "/bin/true";
        argv[idx] = NULL;
        execvp("bwrap", (char* const*)argv);
        _exit(127);
    }
    int status = 0;
    return (waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void
probe_bwrap_once(void)
{
    s_bwrap_ok = run_bwrap_probe(false, false);
    s_bwrap_unshare_pid = s_bwrap_ok ? run_bwrap_probe(true, false) : false;
    s_bwrap_cap_drop = s_bwrap_ok ? run_bwrap_probe(false, true) : false;
}

bool
coding_bwrap_available(void)
{
    pthread_once(&s_bwrap_once, probe_bwrap_once);
    return s_bwrap_ok;
}

bool
coding_bwrap_unshare_pid_available(void)
{
    pthread_once(&s_bwrap_once, probe_bwrap_once);
    return s_bwrap_unshare_pid;
}

bool
coding_bwrap_cap_drop_available(void)
{
    pthread_once(&s_bwrap_once, probe_bwrap_once);
    return s_bwrap_cap_drop;
}

static pthread_once_t s_landlock_once = PTHREAD_ONCE_INIT;
static int            s_landlock_abi = 0;

static void
probe_landlock_once(void)
{
#ifdef PICO_HAVE_LINUX_LANDLOCK
    long abi = syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi >= 1) {
        s_landlock_abi = (int)abi;
    } else {
        s_landlock_abi = 0;
    }
#else
    s_landlock_abi = 0;
#endif
}

int
coding_landlock_abi_version(void)
{
    pthread_once(&s_landlock_once, probe_landlock_once);
    return s_landlock_abi;
}

bool
coding_landlock_available(void)
{
    return coding_landlock_abi_version() >= 1;
}

#ifdef PICO_HAVE_LINUX_LANDLOCK
static void
landlock_add_path(int ruleset_fd, const char* path, uint64_t access, uint64_t file_mask)
{
    if (!path || !path[0]) {
        return;
    }
    int fd = open(path, O_PATH | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    struct stat st;
    if (fstat(fd, &st) == 0) {
        uint64_t eff = S_ISDIR(st.st_mode) ? access : (access & file_mask);
        if (eff != 0) {
            struct landlock_path_beneath_attr attr;
            memset(&attr, 0, sizeof(attr));
            attr.allowed_access = eff;
            attr.parent_fd = fd;
            (void)syscall(SYS_landlock_add_rule, ruleset_fd, LANDLOCK_RULE_PATH_BENEATH, &attr, 0);
        }
    }
    close(fd);
}
#endif

bool
coding_landlock_apply_ex(const char*        workspace_root,
                         const char* const* extra_writable_dirs,
                         size_t             extra_writable_dir_count,
                         ai_sandbox_mode_t  sandbox_mode,
                         bool               allow_pty,
                         bool               allow_network)
{
    if (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS) {
        return true;
    }
#ifdef PICO_HAVE_LINUX_LANDLOCK
    int abi = coding_landlock_abi_version();
    if (abi < 1) {
        return false;
    }
    uint64_t fs_read = LANDLOCK_ACCESS_FS_EXECUTE |
                       LANDLOCK_ACCESS_FS_READ_FILE |
                       LANDLOCK_ACCESS_FS_READ_DIR;
    uint64_t fs_write = LANDLOCK_ACCESS_FS_WRITE_FILE |
                        LANDLOCK_ACCESS_FS_REMOVE_DIR |
                        LANDLOCK_ACCESS_FS_REMOVE_FILE |
                        LANDLOCK_ACCESS_FS_MAKE_CHAR |
                        LANDLOCK_ACCESS_FS_MAKE_DIR |
                        LANDLOCK_ACCESS_FS_MAKE_REG |
                        LANDLOCK_ACCESS_FS_MAKE_SOCK |
                        LANDLOCK_ACCESS_FS_MAKE_FIFO |
                        LANDLOCK_ACCESS_FS_MAKE_BLOCK |
                        LANDLOCK_ACCESS_FS_MAKE_SYM;
    uint64_t file_mask = LANDLOCK_ACCESS_FS_EXECUTE |
                         LANDLOCK_ACCESS_FS_READ_FILE |
                         LANDLOCK_ACCESS_FS_WRITE_FILE;
    uint64_t fs_file_rw = LANDLOCK_ACCESS_FS_READ_FILE |
                          LANDLOCK_ACCESS_FS_WRITE_FILE;
#ifdef LANDLOCK_ACCESS_FS_REFER
    if (abi >= 2) {
        fs_write |= LANDLOCK_ACCESS_FS_REFER;
    }
#endif
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
    if (abi >= 3) {
        fs_write |= LANDLOCK_ACCESS_FS_TRUNCATE;
        file_mask |= LANDLOCK_ACCESS_FS_TRUNCATE;
        fs_file_rw |= LANDLOCK_ACCESS_FS_TRUNCATE;
    }
#endif

    struct {
        uint64_t handled_access_fs;
        uint64_t handled_access_net;
    } ruleset_attr;
    memset(&ruleset_attr, 0, sizeof(ruleset_attr));
    ruleset_attr.handled_access_fs = fs_read | fs_write;
    size_t attr_sz = sizeof(uint64_t);
    if (abi >= 4 && !allow_network) {
#ifndef PICO_LL_NET_BIND_TCP
#define PICO_LL_NET_BIND_TCP    (1ULL << 0)
#define PICO_LL_NET_CONNECT_TCP (1ULL << 1)
#endif
        ruleset_attr.handled_access_net = PICO_LL_NET_BIND_TCP | PICO_LL_NET_CONNECT_TCP;
        attr_sz = sizeof(ruleset_attr);
    }

    int ruleset_fd = (int)syscall(SYS_landlock_create_ruleset, &ruleset_attr, attr_sz, 0);
    if (ruleset_fd < 0 && attr_sz > sizeof(uint64_t)) {
        /* Fallback to FS-only ruleset if kernel rejects net field */
        ruleset_attr.handled_access_net = 0;
        ruleset_fd = (int)syscall(SYS_landlock_create_ruleset, &ruleset_attr, sizeof(uint64_t), 0);
    }
    if (ruleset_fd < 0) {
        return false;
    }

    landlock_add_path(ruleset_fd, "/", fs_read, file_mask);
    landlock_add_path(ruleset_fd, "/dev/null", fs_file_rw, file_mask);
    if (allow_pty) {
        landlock_add_path(ruleset_fd, "/dev/tty", fs_file_rw, file_mask);
        landlock_add_path(ruleset_fd, "/dev/ptmx", fs_file_rw, file_mask);
        landlock_add_path(ruleset_fd, "/dev/pts", fs_read | fs_write, file_mask);
    }
    if (sandbox_mode == AI_SANDBOX_WORKSPACE_WRITE) {
        landlock_add_path(ruleset_fd, workspace_root, fs_read | fs_write, file_mask);
        for (size_t i = 0; i < extra_writable_dir_count; i++) {
            if (extra_writable_dirs && extra_writable_dirs[i] && extra_writable_dirs[i][0]) {
                landlock_add_path(ruleset_fd, extra_writable_dirs[i], fs_read | fs_write, file_mask);
            }
        }
        const char* tmpdir = getenv("TMPDIR");
        if (tmpdir && tmpdir[0] && strcmp(tmpdir, "/tmp") != 0 && strcmp(tmpdir, "/") != 0) {
            landlock_add_path(ruleset_fd, tmpdir, fs_read | fs_write, file_mask);
        }
    }

    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        close(ruleset_fd);
        return false;
    }
    long rc = syscall(SYS_landlock_restrict_self, ruleset_fd, 0);
    close(ruleset_fd);
    return (rc == 0);
#else
    (void)workspace_root;
    (void)extra_writable_dirs;
    (void)extra_writable_dir_count;
    (void)allow_pty;
    (void)allow_network;
    return false;
#endif
}

bool
coding_landlock_apply(const char*        workspace_root,
                      const char* const* extra_writable_dirs,
                      size_t             extra_writable_dir_count,
                      ai_sandbox_mode_t  sandbox_mode,
                      bool               allow_pty)
{
    return coding_landlock_apply_ex(
        workspace_root, extra_writable_dirs, extra_writable_dir_count, sandbox_mode, allow_pty, true);
}

/* -------------------------------------------------------------------------- */
/* Child environment scrubbing (shell_environment_policy)                     */
/* -------------------------------------------------------------------------- */

extern char** environ;

static pthread_mutex_t       s_env_policy_lock = PTHREAD_MUTEX_INITIALIZER;
static ai_shell_env_policy_t s_env_policy;
static bool                  s_default_network_access = false;

void
coding_sandbox_set_default_network_access(bool allow_network)
{
    pthread_mutex_lock(&s_env_policy_lock);
    s_default_network_access = allow_network;
    pthread_mutex_unlock(&s_env_policy_lock);
}

bool
coding_sandbox_get_default_network_access(void)
{
    pthread_mutex_lock(&s_env_policy_lock);
    bool v = s_default_network_access;
    pthread_mutex_unlock(&s_env_policy_lock);
    return v;
}

void
coding_shell_env_policy_set(const ai_shell_env_policy_t* policy)
{
    pthread_mutex_lock(&s_env_policy_lock);
    if (policy) {
        s_env_policy = *policy;
    } else {
        memset(&s_env_policy, 0, sizeof(s_env_policy));
    }
    pthread_mutex_unlock(&s_env_policy_lock);
}

void
coding_shell_env_policy_get(ai_shell_env_policy_t* out)
{
    if (!out) {
        return;
    }
    pthread_mutex_lock(&s_env_policy_lock);
    *out = s_env_policy;
    pthread_mutex_unlock(&s_env_policy_lock);
}

void
coding_shell_env_policy_reset(void)
{
    pthread_mutex_lock(&s_env_policy_lock);
    memset(&s_env_policy, 0, sizeof(s_env_policy));
    pthread_mutex_unlock(&s_env_policy_lock);
}

bool
coding_shell_env_is_secret_key(const char* key)
{
    if (!key || !key[0]) {
        return false;
    }
    static const char* const k_exempt[] = {
        "KEYMAP",
        "GPG_TTY",
    };
    for (size_t i = 0; i < sizeof(k_exempt) / sizeof(k_exempt[0]); i++) {
        if (strcasecmp(key, k_exempt[i]) == 0) {
            return false;
        }
    }
    static const char* const k_secret_substrings[] = {
        "KEY",
        "SECRET",
        "TOKEN",
        "PASSWORD",
        "PASSWD",
        "CREDENTIAL",
        "PRIVATE",
        "AUTH",
        "COOKIE",
        "DSN",
        "BEARER",
    };
    for (size_t i = 0; i < sizeof(k_secret_substrings) / sizeof(k_secret_substrings[0]); i++) {
        if (strcasestr(key, k_secret_substrings[i]) != NULL) {
            return true;
        }
    }
    return false;
}

static bool
env_key_matches_patterns(const char* key,
                         const char  patterns[AI_MAX_ENV_RULES][64],
                         size_t      count)
{
    for (size_t i = 0; i < count; i++) {
        if (!patterns[i][0]) {
            continue;
        }
        if (fnmatch(patterns[i], key, FNM_CASEFOLD) == 0) {
            return true;
        }
    }
    return false;
}

static bool
is_minimal_env_key(const char* key)
{
    static const char* const k_minimal[] = {
        "PATH", "HOME", "USER", "LOGNAME", "SHELL", "LANG", "TERM", "COLORTERM", "TMPDIR", "TZ",
    };
    if (strncmp(key, "LC_", 3) == 0) {
        return true;
    }
    for (size_t i = 0; i < sizeof(k_minimal) / sizeof(k_minimal[0]); i++) {
        if (strcmp(key, k_minimal[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool
env_list_set(char*** list_ptr, size_t* count_ptr, size_t* cap_ptr, const char* key, const char* val)
{
    size_t klen = strlen(key);
    size_t vlen = val ? strlen(val) : 0;
    char*  entry = (char*)malloc(klen + 1 + vlen + 1);
    if (!entry) {
        return false;
    }
    memcpy(entry, key, klen);
    entry[klen] = '=';
    if (vlen > 0) {
        memcpy(entry + klen + 1, val, vlen);
    }
    entry[klen + 1 + vlen] = '\0';

    for (size_t i = 0; i < *count_ptr; i++) {
        if (strncmp((*list_ptr)[i], key, klen) == 0 && (*list_ptr)[i][klen] == '=') {
            free((*list_ptr)[i]);
            (*list_ptr)[i] = entry;
            return true;
        }
    }
    if (*count_ptr + 2 > *cap_ptr) {
        size_t ncap = (*cap_ptr == 0) ? 32 : (*cap_ptr * 2);
        char** nl = (char**)realloc(*list_ptr, ncap * sizeof(char*));
        if (!nl) {
            free(entry);
            return false;
        }
        *list_ptr = nl;
        *cap_ptr = ncap;
    }
    (*list_ptr)[(*count_ptr)++] = entry;
    (*list_ptr)[*count_ptr] = NULL;
    return true;
}

char**
coding_shell_build_child_env(ai_sandbox_mode_t sandbox_mode)
{
    ai_shell_env_policy_t pol;
    coding_shell_env_policy_get(&pol);

    char** list = NULL;
    size_t count = 0;
    size_t cap = 0;
    bool   has_path = false;

    if (environ) {
        for (size_t i = 0; environ[i] != NULL; i++) {
            const char* eq = strchr(environ[i], '=');
            if (!eq || eq == environ[i]) {
                continue;
            }
            size_t klen = (size_t)(eq - environ[i]);
            char*  key = (char*)malloc(klen + 1);
            if (!key) {
                continue;
            }
            memcpy(key, environ[i], klen);
            key[klen] = '\0';

            bool keep = false;
            if (env_key_matches_patterns(key, pol.exclude, pol.exclude_count)) {
                keep = false;
            } else if (env_key_matches_patterns(key, pol.include, pol.include_count)) {
                keep = true;
            } else if (pol.mode == AI_ENV_POLICY_NONE) {
                keep = is_minimal_env_key(key);
            } else if (pol.mode == AI_ENV_POLICY_CORE &&
                       sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
                keep = !coding_shell_env_is_secret_key(key);
            } else {
                keep = true;
            }

            if (keep) {
                if (strcmp(key, "PATH") == 0) {
                    has_path = true;
                }
                env_list_set(&list, &count, &cap, key, eq + 1);
            }
            free(key);
        }
    }

    for (size_t i = 0; i < pol.set_count; i++) {
        if (pol.set_keys[i][0]) {
            if (strcmp(pol.set_keys[i], "PATH") == 0) {
                has_path = true;
            }
            env_list_set(&list, &count, &cap, pol.set_keys[i], pol.set_vals[i]);
        }
    }

    if (!has_path) {
        env_list_set(&list, &count, &cap, "PATH", "/usr/local/bin:/usr/bin:/bin");
    }

    if (!list) {
        list = (char**)calloc(1, sizeof(char*));
    }
    return list;
}

void
coding_shell_free_child_env(char** envp)
{
    if (!envp) {
        return;
    }
    for (size_t i = 0; envp[i] != NULL; i++) {
        free(envp[i]);
    }
    free(envp);
}

typedef struct {
    char*  head;
    size_t head_len;
    char*  tail;
    size_t tail_len;
    size_t tail_pos;
    size_t total_len;
    bool   truncated;
    int    spill_fd;
    char   spill_path[256];
} stream_capture_t;

static void
capture_init(stream_capture_t* cap)
{
    memset(cap, 0, sizeof(*cap));
    cap->spill_fd = -1;
}

static void
capture_append(stream_capture_t* cap, const char* data, size_t len)
{
    if (!cap || !data || len == 0) {
        return;
    }
    cap->total_len += len;

    if (!cap->truncated && cap->total_len <= CODING_SHELL_INLINE_LIMIT) {
        size_t need = cap->head_len + len + 1;
        char*  nb = (char*)realloc(cap->head, need);
        if (nb) {
            memcpy(nb + cap->head_len, data, len);
            nb[cap->head_len + len] = '\0';
            cap->head = nb;
            cap->head_len += len;
        }
        return;
    }

    if (!cap->truncated) {
        cap->truncated = true;
        snprintf(cap->spill_path, sizeof(cap->spill_path), "/tmp/pico-agent-cmd-XXXXXX");
        cap->spill_fd = mkstemp(cap->spill_path);
        if (cap->spill_fd >= 0 && cap->head && cap->head_len > 0) {
            ssize_t w = write(cap->spill_fd, cap->head, cap->head_len);
            (void)w;
        }
        if (cap->head_len > CODING_SHELL_HEAD_KEEP) {
            cap->head[CODING_SHELL_HEAD_KEEP] = '\0';
            cap->head_len = CODING_SHELL_HEAD_KEEP;
        }
        cap->tail = (char*)calloc(CODING_SHELL_TAIL_KEEP + 1, 1);
    }

    if (cap->spill_fd >= 0) {
        ssize_t w = write(cap->spill_fd, data, len);
        (void)w;
    }

    if (cap->tail) {
        for (size_t i = 0; i < len; i++) {
            cap->tail[cap->tail_pos] = data[i];
            cap->tail_pos = (cap->tail_pos + 1) % CODING_SHELL_TAIL_KEEP;
            if (cap->tail_len < CODING_SHELL_TAIL_KEEP) {
                cap->tail_len++;
            }
        }
    }
}

static char*
capture_finalize(stream_capture_t* cap)
{
    if (cap->spill_fd >= 0) {
        close(cap->spill_fd);
        cap->spill_fd = -1;
    }
    if (!cap->truncated) {
        char* out = cap->head ? cap->head : strdup("");
        cap->head = NULL;
        free(cap->tail);
        cap->tail = NULL;
        return out;
    }

    size_t hlen = cap->head ? cap->head_len : 0;
    size_t tlen = cap->tail ? cap->tail_len : 0;
    char   marker[320];
    int    mlen = snprintf(marker,
                        sizeof(marker),
                        "\n... [truncated %zu total bytes; full log: %s] ...\n",
                        cap->total_len,
                        cap->spill_path[0] ? cap->spill_path : "unavailable");
    if (mlen < 0) {
        mlen = 0;
    }
    char* out = (char*)malloc(hlen + (size_t)mlen + tlen + 1);
    if (!out) {
        free(cap->head);
        free(cap->tail);
        return strdup("");
    }
    size_t pos = 0;
    if (hlen > 0) {
        memcpy(out + pos, cap->head, hlen);
        pos += hlen;
    }
    if (mlen > 0) {
        memcpy(out + pos, marker, (size_t)mlen);
        pos += (size_t)mlen;
    }
    if (tlen > 0 && cap->tail) {
        if (tlen < CODING_SHELL_TAIL_KEEP) {
            memcpy(out + pos, cap->tail, tlen);
            pos += tlen;
        } else {
            size_t first = CODING_SHELL_TAIL_KEEP - cap->tail_pos;
            memcpy(out + pos, cap->tail + cap->tail_pos, first);
            pos += first;
            memcpy(out + pos, cap->tail, cap->tail_pos);
            pos += cap->tail_pos;
        }
    }
    out[pos] = '\0';
    free(cap->head);
    free(cap->tail);
    cap->head = NULL;
    cap->tail = NULL;
    return out;
}

static void
set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

static int64_t
monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

int
coding_shell_run_ex(const char*            workspace_root,
                    const char* const*     extra_writable_dirs,
                    size_t                 extra_writable_dir_count,
                    const char*            cwd,
                    const char*            command,
                    ai_sandbox_mode_t      sandbox_mode,
                    bool                   allow_network,
                    int                    timeout_ms,
                    const volatile bool*   cancel_token,
                    ai_coding_output_cb    on_output_chunk,
                    void*                  chunk_udata,
                    coding_shell_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    out_res->exit_code = -1;

    if (!command || !command[0]) {
        out_res->stderr_buf = strdup("empty command");
        out_res->stdout_buf = strdup("");
        return -1;
    }

    char root_real[PATH_MAX];
    const char* raw_root = (workspace_root && workspace_root[0]) ? workspace_root : ".";
    if (!realpath(raw_root, root_real)) {
        out_res->stderr_buf = strdup("invalid workspace_root");
        out_res->stdout_buf = strdup("");
        return -1;
    }

    char   extra_real[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t extra_n = canonicalize_extra_dirs(extra_writable_dirs, extra_writable_dir_count, extra_real);

    char eff_cwd[PATH_MAX];
    char err_buf[256] = {0};
    if (cwd && cwd[0]) {
        bool allow_outside = (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
        if (coding_resolve_path_ex(root_real,
                                   extra_writable_dirs,
                                   extra_writable_dir_count,
                                   cwd,
                                   false,
                                   allow_outside,
                                   false,
                                   eff_cwd,
                                   sizeof(eff_cwd),
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
            out_res->stderr_buf = strdup(err_buf[0] ? err_buf : "invalid cwd");
            out_res->stdout_buf = strdup("");
            return -1;
        }
    } else {
        snprintf(eff_cwd, sizeof(eff_cwd), "%s", root_real);
    }

    char git_dir_root[PATH_MAX];
    char git_common_root[PATH_MAX];
    char git_hooks_path[PATH_MAX + 32];
    char git_config_path[PATH_MAX + 32];
    char git_head_path[PATH_MAX + 32];
    char git_file_path[PATH_MAX + 16];
    char git_common_hooks[PATH_MAX + 32];
    char git_common_config[PATH_MAX + 32];
    bool has_git_hooks = false;
    bool has_git_config = false;
    bool has_git_head = false;
    bool has_git_file = false;
    bool has_common_hooks = false;
    bool has_common_config = false;
    struct stat gst;
    if (snprintf(git_file_path, sizeof(git_file_path), "%s/.git", root_real) <
            (int)sizeof(git_file_path) &&
        stat(git_file_path, &gst) == 0 && S_ISREG(gst.st_mode)) {
        has_git_file = true;
    }
    if (resolve_git_dir_for_root(
            root_real, git_dir_root, sizeof(git_dir_root), git_common_root, sizeof(git_common_root))) {
        if (snprintf(git_hooks_path, sizeof(git_hooks_path), "%s/hooks", git_dir_root) <
                (int)sizeof(git_hooks_path) &&
            stat(git_hooks_path, &gst) == 0 && S_ISDIR(gst.st_mode)) {
            has_git_hooks = true;
        }
        if (snprintf(git_config_path, sizeof(git_config_path), "%s/config", git_dir_root) <
                (int)sizeof(git_config_path) &&
            stat(git_config_path, &gst) == 0 && S_ISREG(gst.st_mode)) {
            has_git_config = true;
        }
        if (snprintf(git_head_path, sizeof(git_head_path), "%s/HEAD", git_dir_root) <
                (int)sizeof(git_head_path) &&
            stat(git_head_path, &gst) == 0 && S_ISREG(gst.st_mode)) {
            has_git_head = true;
        }
        if (git_common_root[0]) {
            if (snprintf(git_common_hooks, sizeof(git_common_hooks), "%s/hooks", git_common_root) <
                    (int)sizeof(git_common_hooks) &&
                stat(git_common_hooks, &gst) == 0 && S_ISDIR(gst.st_mode)) {
                has_common_hooks = true;
            }
            if (snprintf(git_common_config, sizeof(git_common_config), "%s/config", git_common_root) <
                    (int)sizeof(git_common_config) &&
                stat(git_common_config, &gst) == 0 && S_ISREG(gst.st_mode)) {
                has_common_config = true;
            }
        }
    }

    if (timeout_ms <= 0) {
        timeout_ms = CODING_SHELL_DEFAULT_TIMEOUT_MS;
    }
    if (timeout_ms > CODING_SHELL_MAX_TIMEOUT_MS) {
        timeout_ms = CODING_SHELL_MAX_TIMEOUT_MS;
    }

    const char* forced_backend = getenv("PICO_AGENT_SANDBOX_BACKEND");
    bool        use_bwrap = false;
    bool        use_landlock = false;
    if (sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
        if (forced_backend && strcasecmp(forced_backend, "landlock") == 0) {
            use_landlock = coding_landlock_available();
        } else if (forced_backend && strcasecmp(forced_backend, "direct") == 0) {
            use_bwrap = false;
            use_landlock = false;
        } else {
            use_bwrap = coding_bwrap_available();
            use_landlock = !use_bwrap && coding_landlock_available();
        }
    }
    bool use_unshare_pid = use_bwrap && coding_bwrap_unshare_pid_available();
    bool use_cap_drop = use_bwrap && coding_bwrap_cap_drop_available();
    if (sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS && !use_bwrap && !use_landlock) {
        const char* strict_sb = getenv("PICO_AGENT_SANDBOX_STRICT");
        if (strict_sb && strcmp(strict_sb, "1") == 0) {
            snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "unavailable");
            out_res->exit_code = -1;
            out_res->stdout_buf = strdup("");
            out_res->stderr_buf = strdup(
                "sandbox backend unavailable (PICO_AGENT_SANDBOX_STRICT=1 refuses unsandboxed execution)");
            return -1;
        }
    }
    if (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS) {
        snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "danger-full-access");
    } else if (use_bwrap) {
        snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "bwrap");
    } else if (use_landlock) {
        snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "landlock");
    } else {
        snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "direct");
    }

    char extra_git_hooks[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char extra_git_config[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    bool extra_has_hooks[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    bool extra_has_config[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    char root_pico_dir[PATH_MAX + 32];
    char root_codex_dir[PATH_MAX + 32];
    char root_agents_dir[PATH_MAX + 32];
    bool has_root_pico = (snprintf(root_pico_dir, sizeof(root_pico_dir), "%s/.pico-agent", root_real) <
                              (int)sizeof(root_pico_dir) &&
                          stat(root_pico_dir, &gst) == 0 && S_ISDIR(gst.st_mode));
    bool has_root_codex = (snprintf(root_codex_dir, sizeof(root_codex_dir), "%s/.codex", root_real) <
                               (int)sizeof(root_codex_dir) &&
                           stat(root_codex_dir, &gst) == 0 && S_ISDIR(gst.st_mode));
    bool has_root_agents = (snprintf(root_agents_dir, sizeof(root_agents_dir), "%s/.agents", root_real) <
                                (int)sizeof(root_agents_dir) &&
                            stat(root_agents_dir, &gst) == 0 && S_ISDIR(gst.st_mode));
    char extra_pico_dir[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char extra_codex_dir[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char extra_agents_dir[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    bool extra_has_pico[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    bool extra_has_codex[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    bool extra_has_agents[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    for (size_t i = 0; i < extra_n; i++) {
        struct stat egst;
        char        egdir[PATH_MAX];
        char        egcommon[PATH_MAX];
        if (resolve_git_dir_for_root(
                extra_real[i], egdir, sizeof(egdir), egcommon, sizeof(egcommon))) {
            if (snprintf(extra_git_hooks[i], sizeof(extra_git_hooks[i]), "%s/hooks", egdir) <
                    (int)sizeof(extra_git_hooks[i]) &&
                stat(extra_git_hooks[i], &egst) == 0 && S_ISDIR(egst.st_mode)) {
                extra_has_hooks[i] = true;
            }
            if (snprintf(extra_git_config[i], sizeof(extra_git_config[i]), "%s/config", egdir) <
                    (int)sizeof(extra_git_config[i]) &&
                stat(extra_git_config[i], &egst) == 0 && S_ISREG(egst.st_mode)) {
                extra_has_config[i] = true;
            }
        }
        if (snprintf(extra_pico_dir[i], sizeof(extra_pico_dir[i]), "%s/.pico-agent", extra_real[i]) <
                (int)sizeof(extra_pico_dir[i]) &&
            stat(extra_pico_dir[i], &egst) == 0 && S_ISDIR(egst.st_mode)) {
            extra_has_pico[i] = true;
        }
        if (snprintf(extra_codex_dir[i], sizeof(extra_codex_dir[i]), "%s/.codex", extra_real[i]) <
                (int)sizeof(extra_codex_dir[i]) &&
            stat(extra_codex_dir[i], &egst) == 0 && S_ISDIR(egst.st_mode)) {
            extra_has_codex[i] = true;
        }
        if (snprintf(extra_agents_dir[i], sizeof(extra_agents_dir[i]), "%s/.agents", extra_real[i]) <
                (int)sizeof(extra_agents_dir[i]) &&
            stat(extra_agents_dir[i], &egst) == 0 && S_ISDIR(egst.st_mode)) {
            extra_has_agents[i] = true;
        }
    }

    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        if (out_pipe[0] >= 0) {
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        if (err_pipe[0] >= 0) {
            close(err_pipe[0]);
            close(err_pipe[1]);
        }
        out_res->stdout_buf = strdup("");
        out_res->stderr_buf = strdup("failed to create pipes");
        return -1;
    }

    char** child_env = coding_shell_build_child_env(sandbox_mode);
    pid_t  pid = fork();
    if (pid < 0) {
        coding_shell_free_child_env(child_env);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        out_res->stdout_buf = strdup("");
        out_res->stderr_buf = strdup("fork failed");
        return -1;
    }

    if (pid == 0) {
        (void)setpgid(0, 0);
        close(out_pipe[0]);
        close(err_pipe[0]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[1]);
        close(err_pipe[1]);

#ifdef __linux__
        if (sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
            struct rlimit rl = {0, 0};
            (void)setrlimit(RLIMIT_CORE, &rl);
        }
#endif
        if (use_bwrap) {
            const char* argv[224];
            int         idx = 0;
            argv[idx++] = "bwrap";
            argv[idx++] = "--die-with-parent";
            argv[idx++] = "--new-session";
            argv[idx++] = "--ro-bind";
            argv[idx++] = "/";
            argv[idx++] = "/";
            argv[idx++] = "--dev";
            argv[idx++] = "/dev";
            argv[idx++] = "--proc";
            argv[idx++] = "/proc";
            argv[idx++] = "--tmpfs";
            argv[idx++] = "/tmp";
            if (use_unshare_pid) {
                argv[idx++] = "--unshare-pid";
            }
            if (use_cap_drop) {
                argv[idx++] = "--cap-drop";
                argv[idx++] = "ALL";
            }
            if (!allow_network) {
                argv[idx++] = "--unshare-net";
            }
            if (sandbox_mode == AI_SANDBOX_WORKSPACE_WRITE) {
                argv[idx++] = "--bind";
                argv[idx++] = root_real;
                argv[idx++] = root_real;
                for (size_t i = 0; i < extra_n && idx + 3 < 160; i++) {
                    argv[idx++] = "--bind";
                    argv[idx++] = extra_real[i];
                    argv[idx++] = extra_real[i];
                }
                if (has_git_file && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_file_path;
                    argv[idx++] = git_file_path;
                }
                if (has_git_hooks && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_hooks_path;
                    argv[idx++] = git_hooks_path;
                }
                if (has_git_config && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_config_path;
                    argv[idx++] = git_config_path;
                }
                if (has_git_head && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_head_path;
                    argv[idx++] = git_head_path;
                }
                if (has_common_hooks && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_common_hooks;
                    argv[idx++] = git_common_hooks;
                }
                if (has_common_config && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_common_config;
                    argv[idx++] = git_common_config;
                }
                if (has_root_pico && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = root_pico_dir;
                    argv[idx++] = root_pico_dir;
                }
                if (has_root_codex && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = root_codex_dir;
                    argv[idx++] = root_codex_dir;
                }
                if (has_root_agents && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = root_agents_dir;
                    argv[idx++] = root_agents_dir;
                }
                for (size_t i = 0; i < extra_n && idx + 15 < 210; i++) {
                    if (extra_has_hooks[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = extra_git_hooks[i];
                        argv[idx++] = extra_git_hooks[i];
                    }
                    if (extra_has_config[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = extra_git_config[i];
                        argv[idx++] = extra_git_config[i];
                    }
                    if (extra_has_pico[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = extra_pico_dir[i];
                        argv[idx++] = extra_pico_dir[i];
                    }
                    if (extra_has_codex[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = extra_codex_dir[i];
                        argv[idx++] = extra_codex_dir[i];
                    }
                    if (extra_has_agents[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = extra_agents_dir[i];
                        argv[idx++] = extra_agents_dir[i];
                    }
                }
            } else {
                if (strncmp(root_real, "/tmp/", 5) == 0 || strcmp(root_real, "/tmp") == 0) {
                    /* Preserve read-only access to workspaces under /tmp after --tmpfs /tmp */
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = root_real;
                    argv[idx++] = root_real;
                }
                for (size_t i = 0; i < extra_n && idx + 3 < 180; i++) {
                    if (strncmp(extra_real[i], "/tmp/", 5) == 0 ||
                        strcmp(extra_real[i], "/tmp") == 0) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = extra_real[i];
                        argv[idx++] = extra_real[i];
                    }
                }
            }
            argv[idx++] = "--chdir";
            argv[idx++] = eff_cwd;
            argv[idx++] = "--";
            argv[idx++] = "/bin/sh";
            argv[idx++] = "-c";
            argv[idx++] = command;
            argv[idx] = NULL;
            execvpe("bwrap", (char* const*)argv, child_env);
            _exit(127);
        }

        if (use_landlock) {
            const char* extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
            for (size_t i = 0; i < extra_n; i++) {
                extra_ptrs[i] = extra_real[i];
            }
            if (!coding_landlock_apply_ex(
                    root_real, extra_ptrs, extra_n, sandbox_mode, false, allow_network)) {
                _exit(125);
            }
        }
        if (chdir(eff_cwd) != 0) {
            _exit(126);
        }
        {
            char* const sh_argv[] = {(char*)"sh", (char*)"-c", (char*)command, NULL};
            execve("/bin/sh", sh_argv, child_env);
        }
        _exit(127);
    }

    coding_shell_free_child_env(child_env);

    (void)setpgid(pid, pid);
    close(out_pipe[1]);
    close(err_pipe[1]);
    set_nonblocking(out_pipe[0]);
    set_nonblocking(err_pipe[0]);

    stream_capture_t cap_out;
    stream_capture_t cap_err;
    capture_init(&cap_out);
    capture_init(&cap_err);

    bool    out_open = true;
    bool    err_open = true;
    bool    killed = false;
    int64_t deadline = monotonic_ms() + (int64_t)timeout_ms;

    while (out_open || err_open) {
        if (cancel_token && *cancel_token) {
            out_res->cancelled = true;
            if (!killed) {
                (void)kill(-pid, SIGKILL);
                (void)kill(pid, SIGKILL);
                killed = true;
            }
            break;
        }
        if (monotonic_ms() >= deadline) {
            out_res->timed_out = true;
            if (!killed) {
                (void)kill(-pid, SIGKILL);
                (void)kill(pid, SIGKILL);
                killed = true;
            }
            break;
        }

        struct pollfd pfds[2];
        nfds_t        nfds = 0;
        int           out_idx = -1;
        int           err_idx = -1;
        if (out_open) {
            out_idx = (int)nfds;
            pfds[nfds].fd = out_pipe[0];
            pfds[nfds].events = POLLIN | POLLHUP;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (err_open) {
            err_idx = (int)nfds;
            pfds[nfds].fd = err_pipe[0];
            pfds[nfds].events = POLLIN | POLLHUP;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int prc = poll(pfds, nfds, 50);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        char buf[4096];
        if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            for (;;) {
                ssize_t n = read(out_pipe[0], buf, sizeof(buf) - 1);
                if (n > 0) {
                    buf[n] = '\0';
                    capture_append(&cap_out, buf, (size_t)n);
                    if (on_output_chunk) {
                        on_output_chunk("stdout", buf, chunk_udata);
                    }
                } else if (n == 0) {
                    out_open = false;
                    break;
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    out_open = false;
                    break;
                }
            }
        }
        if (err_idx >= 0 && (pfds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            for (;;) {
                ssize_t n = read(err_pipe[0], buf, sizeof(buf) - 1);
                if (n > 0) {
                    buf[n] = '\0';
                    capture_append(&cap_err, buf, (size_t)n);
                    if (on_output_chunk) {
                        on_output_chunk("stderr", buf, chunk_udata);
                    }
                } else if (n == 0) {
                    err_open = false;
                    break;
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    err_open = false;
                    break;
                }
            }
        }
    }

    close(out_pipe[0]);
    close(err_pipe[0]);

    int status = 0;
    if (killed) {
        for (int i = 0; i < 40; i++) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid || w < 0) {
                break;
            }
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 25000000L};
            nanosleep(&ts, NULL);
        }
    } else {
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }

    if (out_res->timed_out || out_res->cancelled) {
        out_res->exit_code = -1;
    } else if (WIFEXITED(status)) {
        out_res->exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        out_res->exit_code = 128 + WTERMSIG(status);
    }

    out_res->truncated = cap_out.truncated || cap_err.truncated;
    if (cap_out.spill_path[0]) {
        snprintf(out_res->log_path, sizeof(out_res->log_path), "%s", cap_out.spill_path);
    } else if (cap_err.spill_path[0]) {
        snprintf(out_res->log_path, sizeof(out_res->log_path), "%s", cap_err.spill_path);
    }
    out_res->stdout_buf = capture_finalize(&cap_out);
    out_res->stderr_buf = capture_finalize(&cap_err);
    return 0;
}

int
coding_shell_run(const char*            workspace_root,
                 const char*            cwd,
                 const char*            command,
                 ai_sandbox_mode_t      sandbox_mode,
                 bool                   allow_network,
                 int                    timeout_ms,
                 const volatile bool*   cancel_token,
                 ai_coding_output_cb    on_output_chunk,
                 void*                  chunk_udata,
                 coding_shell_result_t* out_res)
{
    return coding_shell_run_ex(workspace_root,
                               NULL,
                               0,
                               cwd,
                               command,
                               sandbox_mode,
                               allow_network,
                               timeout_ms,
                               cancel_token,
                               on_output_chunk,
                               chunk_udata,
                               out_res);
}

static bool
has_unquoted_single_amp(const char* command)
{
    if (!command) {
        return false;
    }
    char quote = 0;
    for (const char* p = command; *p; p++) {
        if (quote) {
            if (*p == '\\' && quote == '"' && p[1]) {
                p++;
                continue;
            }
            if (*p == quote) {
                quote = 0;
            }
            continue;
        }
        if (*p == '\\' && p[1]) {
            p++;
            continue;
        }
        if (*p == '\'' || *p == '"') {
            quote = *p;
            continue;
        }
        if (*p == '&') {
            if (p[1] == '&' || (p > command && p[-1] == '&')) {
                return true;
            }
            /* Skip fd redirection forms like 2>&1, >&2, <&0 */
            if (p > command && (p[-1] == '>' || p[-1] == '<')) {
                continue;
            }
            return true;
        }
    }
    return false;
}

static bool
command_has_shell_chaining(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    return strpbrk(command, ";|`\n><") != NULL || has_unquoted_single_amp(command) ||
           strstr(command, "&&") != NULL || strstr(command, "||") != NULL ||
           strstr(command, "$(") != NULL;
}

static void
extract_command_prefix(const char* command, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!command) {
        return;
    }
    while (*command && isspace((unsigned char)*command)) {
        command++;
    }
    size_t pos = 0;
    int    tokens = 0;
    const char* p = command;
    while (*p && tokens < 2 && pos + 2 < cap) {
        if (*p == '|' || *p == '&' || *p == ';') {
            break;
        }
        if (isspace((unsigned char)*p)) {
            if (tokens == 1) {
                break;
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (!*p || *p == '|' || *p == '&' || *p == ';') {
                break;
            }
            if (pos > 0 && pos + 1 < cap) {
                out[pos++] = ' ';
            }
            tokens++;
            continue;
        }
        out[pos++] = *p++;
    }
    out[pos] = '\0';
}

bool
coding_resolve_git_dirs(const char* workspace_root,
                        char*       out_git_dir,
                        size_t      dir_cap,
                        char*       out_common_dir,
                        size_t      common_cap)
{
    if (!workspace_root || !workspace_root[0]) {
        if (out_git_dir && dir_cap > 0) {
            out_git_dir[0] = '\0';
        }
        if (out_common_dir && common_cap > 0) {
            out_common_dir[0] = '\0';
        }
        return false;
    }
    char root_real[PATH_MAX];
    const char* canon = realpath(workspace_root, root_real) ? root_real : workspace_root;
    return resolve_git_dir_for_root(canon, out_git_dir, dir_cap, out_common_dir, common_cap);
}

static const char*
skip_leading_env_assignments(const char* seg);

static void
normalize_leading_binary(const char* seg, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!seg || !seg[0]) {
        return;
    }
    const char* p = seg;
    /* Strip leading subshell/grouping tokens like `(rm -rf /)` or `{ ls; }` */
    while (*p && (isspace((unsigned char)*p) || *p == '(' || *p == '{')) {
        p++;
    }
    p = skip_leading_env_assignments(p);
    if (!p || !p[0]) {
        return;
    }
    /* Collapse runs of whitespace and unquote/de-escape the leading command token */
    char   tmp[2048];
    size_t tpos = 0;
    bool   in_lead = true;
    char   quote = 0;
    bool   prev_space = false;
    for (const char* q = p; *q && tpos + 1 < sizeof(tmp); q++) {
        if (in_lead) {
            if (quote) {
                if (*q == '\\' && quote == '"' && q[1]) {
                    tmp[tpos++] = *++q;
                    continue;
                }
                if (*q == quote) {
                    quote = 0;
                    continue;
                }
                tmp[tpos++] = *q;
                continue;
            }
            if (*q == '\\' && q[1] && !isspace((unsigned char)q[1])) {
                tmp[tpos++] = *++q;
                continue;
            }
            if (*q == '\'' || *q == '"') {
                quote = *q;
                continue;
            }
            if (isspace((unsigned char)*q)) {
                in_lead = false;
                if (tpos > 0) {
                    tmp[tpos++] = ' ';
                    prev_space = true;
                }
                continue;
            }
            tmp[tpos++] = *q;
        } else {
            if (quote) {
                if (*q == '\\' && quote == '"' && q[1]) {
                    tmp[tpos++] = *q++;
                    if (tpos + 1 < sizeof(tmp)) {
                        tmp[tpos++] = *q;
                    }
                    continue;
                }
                if (*q == quote) {
                    quote = 0;
                }
                tmp[tpos++] = *q;
                prev_space = false;
                continue;
            }
            if (*q == '\'' || *q == '"') {
                quote = *q;
                tmp[tpos++] = *q;
                prev_space = false;
                continue;
            }
            if (isspace((unsigned char)*q)) {
                if (!prev_space) {
                    tmp[tpos++] = ' ';
                    prev_space = true;
                }
                continue;
            }
            tmp[tpos++] = *q;
            prev_space = false;
        }
    }
    while (tpos > 0 && tmp[tpos - 1] == ' ') {
        tpos--;
    }
    tmp[tpos] = '\0';
    if (!tmp[0]) {
        return;
    }

    /* Find end of first token */
    const char* tok_end = tmp;
    while (*tok_end && !isspace((unsigned char)*tok_end)) {
        tok_end++;
    }
    const char* slash = NULL;
    for (const char* q = tmp; q < tok_end; q++) {
        if (*q == '/') {
            slash = q;
        }
    }
    if (slash && slash + 1 < tok_end) {
        size_t base_len = (size_t)(tok_end - (slash + 1));
        size_t rest_len = strlen(tok_end);
        if (base_len + rest_len + 1 < cap) {
            memcpy(out, slash + 1, base_len);
            memcpy(out + base_len, tok_end, rest_len + 1);
            return;
        }
    }
    snprintf(out, cap, "%s", tmp);
}

static bool
extract_next_shell_token(const char** pp, char* out, size_t cap)
{
    if (!pp || !*pp || !out || cap == 0) {
        return false;
    }
    const char* p = *pp;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (!*p) {
        *pp = p;
        return false;
    }
    size_t pos = 0;
    char   quote = 0;
    while (*p) {
        if (quote) {
            if (*p == '\\' && quote == '"' && p[1]) {
                if (pos + 1 < cap) {
                    out[pos++] = p[1];
                }
                p += 2;
                continue;
            }
            if (*p == quote) {
                quote = 0;
                p++;
                continue;
            }
            if (pos + 1 < cap) {
                out[pos++] = *p;
            }
            p++;
            continue;
        }
        if (*p == '\\' && p[1]) {
            if (pos + 1 < cap) {
                out[pos++] = p[1];
            }
            p += 2;
            continue;
        }
        if (*p == '\'' || *p == '"') {
            quote = *p++;
            continue;
        }
        if (isspace((unsigned char)*p)) {
            break;
        }
        if (pos + 1 < cap) {
            out[pos++] = *p;
        }
        p++;
    }
    out[pos] = '\0';
    *pp = p;
    return true;
}

static bool
unwrap_shell_wrapper(const char* seg, char* out, size_t cap, bool* out_was_shell_c)
{
    if (out_was_shell_c) {
        *out_was_shell_c = false;
    }
    if (!seg || !seg[0] || !out || cap == 0) {
        return false;
    }
    char cur[2048];
    snprintf(cur, sizeof(cur), "%s", seg);
    bool unwrapped_any = false;

    for (int depth = 0; depth < 3; depth++) {
        char norm[2048];
        normalize_leading_binary(cur, norm, sizeof(norm));
        if (!norm[0]) {
            break;
        }
        const char* p = norm;
        char        tok[256];
        if (!extract_next_shell_token(&p, tok, sizeof(tok))) {
            break;
        }
        if (strcmp(tok, "env") == 0) {
            char opt[256];
            const char* save = p;
            while (extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "--") == 0) {
                    save = p;
                    break;
                }
                if (strcmp(opt, "-u") == 0 || strcmp(opt, "-C") == 0 || strcmp(opt, "-S") == 0) {
                    char skip_arg[256];
                    (void)extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                    save = p;
                    continue;
                }
                if (opt[0] == '-' || strchr(opt, '=') != NULL) {
                    save = p;
                    continue;
                }
                /* Non-flag, non-assignment token is the command start */
                p = save;
                break;
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (*p) {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            break;
        }
        if (strcmp(tok, "nohup") == 0 || strcmp(tok, "command") == 0 ||
            strcmp(tok, "exec") == 0 || strcmp(tok, "time") == 0 ||
            strcmp(tok, "setsid") == 0 || strcmp(tok, "stdbuf") == 0 ||
            strcmp(tok, "eval") == 0 || strcmp(tok, "sudo") == 0) {
            if (strcmp(tok, "stdbuf") == 0 || strcmp(tok, "sudo") == 0) {
                char opt[128];
                const char* save = p;
                while (extract_next_shell_token(&p, opt, sizeof(opt))) {
                    if (strcmp(opt, "--") == 0) {
                        save = p;
                        break;
                    }
                    if ((strcmp(tok, "sudo") == 0 &&
                         (strcmp(opt, "-u") == 0 || strcmp(opt, "-g") == 0 ||
                          strcmp(opt, "-C") == 0 || strcmp(opt, "-h") == 0)) ||
                        (strcmp(tok, "stdbuf") == 0 &&
                         (strcmp(opt, "-i") == 0 || strcmp(opt, "-o") == 0 ||
                          strcmp(opt, "-e") == 0))) {
                        char skip_arg[128];
                        (void)extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                        save = p;
                        continue;
                    }
                    if (opt[0] == '-') {
                        save = p;
                        continue;
                    }
                    p = save;
                    break;
                }
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (strcmp(tok, "eval") == 0 && *p) {
                char inner_eval[2048];
                if (extract_next_shell_token(&p, inner_eval, sizeof(inner_eval)) && inner_eval[0]) {
                    snprintf(cur, sizeof(cur), "%s", inner_eval);
                    unwrapped_any = true;
                    if (out_was_shell_c) {
                        *out_was_shell_c = true;
                    }
                    continue;
                }
            }
            if (*p && *p != '-') {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            if (strcmp(tok, "command") == 0 && p[0] == '-' && (p[1] == 'v' || p[1] == 'V')) {
                break;
            }
            break;
        }
        if (strcmp(tok, "nice") == 0) {
            char opt[128];
            const char* save = p;
            while (extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "-n") == 0 || strcmp(opt, "--adjustment") == 0) {
                    char skip_arg[128];
                    (void)extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                    save = p;
                    continue;
                }
                if (opt[0] == '-') {
                    save = p;
                    continue;
                }
                p = save;
                break;
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (*p) {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            break;
        }
        if (strcmp(tok, "timeout") == 0) {
            char opt[128];
            bool skipped_duration = false;
            const char* save = p;
            while (extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "--") == 0) {
                    save = p;
                    continue;
                }
                if (strcmp(opt, "-s") == 0 || strcmp(opt, "-k") == 0 ||
                    strcmp(opt, "--signal") == 0 || strcmp(opt, "--kill-after") == 0) {
                    char skip_arg[128];
                    (void)extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                    save = p;
                    continue;
                }
                if (!skipped_duration && opt[0] == '-') {
                    save = p;
                    continue;
                }
                if (!skipped_duration) {
                    skipped_duration = true;
                    save = p;
                    continue;
                }
                p = save;
                break;
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (skipped_duration && *p) {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            break;
        }
        if (strcmp(tok, "sh") == 0 || strcmp(tok, "bash") == 0 || strcmp(tok, "zsh") == 0 ||
            strcmp(tok, "dash") == 0 || strcmp(tok, "ash") == 0) {
            char opt[128];
            bool saw_c = false;
            while (extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "--") == 0) {
                    break;
                }
                if (opt[0] != '-') {
                    break;
                }
                if (opt[1] == '-') {
                    if (strcmp(opt, "--login") == 0 || strcmp(opt, "--noprofile") == 0 ||
                        strcmp(opt, "--norc") == 0) {
                        continue;
                    }
                    break;
                }
                if (strchr(opt + 1, 'c') != NULL) {
                    saw_c = true;
                    break;
                }
            }
            if (saw_c) {
                const char* save_c = p;
                char        maybe_dd[16];
                if (extract_next_shell_token(&p, maybe_dd, sizeof(maybe_dd)) &&
                    strcmp(maybe_dd, "--") != 0) {
                    p = save_c;
                }
                char inner[2048];
                if (extract_next_shell_token(&p, inner, sizeof(inner)) && inner[0]) {
                    snprintf(cur, sizeof(cur), "%s", inner);
                    unwrapped_any = true;
                    if (out_was_shell_c) {
                        *out_was_shell_c = true;
                    }
                    continue;
                }
            }
            break;
        }
        break;
    }

    if (unwrapped_any) {
        snprintf(out, cap, "%s", cur);
    } else {
        out[0] = '\0';
    }
    return unwrapped_any;
}

static bool
cmd_contains_flag_token(const char* cmd, const char* flag)
{
    if (!cmd || !flag || !flag[0]) {
        return false;
    }
    size_t flen = strlen(flag);
    const char* p = cmd;
    while ((p = strstr(p, flag)) != NULL) {
        bool left_ok = (p == cmd || isspace((unsigned char)p[-1]));
        bool right_ok = (p[flen] == '\0' || isspace((unsigned char)p[flen]) || p[flen] == '=');
        if (left_ok && right_ok) {
            return true;
        }
        p += flen;
    }
    return false;
}

static bool
is_dangerous_command_text(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    static const char* const k_danger[] = {
        "rm -rf",       "rm -fr",      "rm -r ",     "rm --recursive",
        "sudo ",        "su ",         "doas ",      "chmod 777",
        "chmod -R",     "chown ",      "git push",   "git reset --hard",
        "git clean -f", "git clean -d","curl ",      "wget ",
        "nc ",          "ncat ",       "ssh ",       "scp ",
        "rsync ",       "dd ",         "mkfs",       "fdisk",
        "parted",       "kill -9",     "pkill ",     "killall ",
        "npm publish",  "cargo publish","twine upload","eval ",
        ":(){",         "python -c",   "python3 -c", "perl -e",
        "node -e",      "ruby -e",
    };
    for (size_t i = 0; i < sizeof(k_danger) / sizeof(k_danger[0]); i++) {
        if (strcasestr(command, k_danger[i]) != NULL) {
            return true;
        }
    }
    return false;
}

static bool
is_dangerous_command(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    if (is_dangerous_command_text(command)) {
        return true;
    }
    char norm[2048];
    normalize_leading_binary(command, norm, sizeof(norm));
    if (norm[0] && is_dangerous_command_text(norm)) {
        return true;
    }
    char unwrapped[2048];
    if (unwrap_shell_wrapper(command, unwrapped, sizeof(unwrapped), NULL) && unwrapped[0]) {
        if (is_dangerous_command_text(unwrapped)) {
            return true;
        }
        normalize_leading_binary(unwrapped, norm, sizeof(norm));
        if (norm[0] && is_dangerous_command_text(norm)) {
            return true;
        }
    }
    return false;
}

static bool
is_safe_readonly_command(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    /* Reject shell chaining / backgrounding / redirections / grouping / newlines as safe read-only. */
    if (strpbrk(command, ";|><`$\n(){}") != NULL || has_unquoted_single_amp(command) ||
        strstr(command, "&&") != NULL || strstr(command, "||") != NULL) {
        return false;
    }
    char norm[2048];
    normalize_leading_binary(command, norm, sizeof(norm));
    const char* cmd = norm[0] ? norm : command;
    while (*cmd && isspace((unsigned char)*cmd)) {
        cmd++;
    }
    if (!cmd[0]) {
        return false;
    }

    if (strncmp(cmd, "find", 4) == 0 && (cmd[4] == '\0' || isspace((unsigned char)cmd[4]))) {
        static const char* const k_find_unsafe[] = {
            "-exec", "-execdir", "-ok", "-okdir", "-delete",
            "-fls", "-fprint", "-fprintf", "-fprint0",
        };
        for (size_t i = 0; i < sizeof(k_find_unsafe) / sizeof(k_find_unsafe[0]); i++) {
            if (cmd_contains_flag_token(cmd, k_find_unsafe[i])) {
                return false;
            }
        }
        return true;
    }

    if ((strncmp(cmd, "rg ", 3) == 0 || strncmp(cmd, "grep ", 5) == 0)) {
        if (cmd_contains_flag_token(cmd, "--pre") || cmd_contains_flag_token(cmd, "--pre-glob")) {
            return false;
        }
        return true;
    }

    if (strncmp(cmd, "git ", 4) == 0) {
        if (cmd_contains_flag_token(cmd, "--output") || cmd_contains_flag_token(cmd, "-c")) {
            return false;
        }
        if (strncmp(cmd, "git branch", 10) == 0 &&
            (cmd[10] == '\0' || isspace((unsigned char)cmd[10]))) {
            static const char* const k_branch_mut[] = {
                "-d", "-D", "-m", "-M", "-c", "-C", "-f",
                "--delete", "--move", "--copy", "--force",
                "--set-upstream-to", "--unset-upstream",
            };
            for (size_t i = 0; i < sizeof(k_branch_mut) / sizeof(k_branch_mut[0]); i++) {
                if (cmd_contains_flag_token(cmd, k_branch_mut[i])) {
                    return false;
                }
            }
            return true;
        }
    }

    static const char* const k_safe_prefixes[] = {
        "ls",         "pwd",       "cat ",      "head ",      "tail ",
        "wc ",        "echo ",     "uname",     "which ",     "git status",
        "git diff",   "git log",   "git show",  "git rev-parse", "tree",
        "stat ",      "file ",
    };
    for (size_t i = 0; i < sizeof(k_safe_prefixes) / sizeof(k_safe_prefixes[0]); i++) {
        size_t len = strlen(k_safe_prefixes[i]);
        if (strncmp(cmd, k_safe_prefixes[i], len) == 0) {
            if (k_safe_prefixes[i][len - 1] == ' ' || cmd[len] == '\0' ||
                isspace((unsigned char)cmd[len])) {
                return true;
            }
        }
    }
    return false;
}

static pthread_mutex_t       s_exec_rules_lock = PTHREAD_MUTEX_INITIALIZER;
static ai_exec_policy_rule_t s_exec_rules[AI_MAX_EXEC_POLICY_RULES];
static size_t                s_exec_rules_count = 0;

void
coding_exec_policy_set_rules(const ai_exec_policy_rule_t* rules, size_t count)
{
    pthread_mutex_lock(&s_exec_rules_lock);
    s_exec_rules_count = 0;
    if (rules && count > 0) {
        size_t n = count < AI_MAX_EXEC_POLICY_RULES ? count : AI_MAX_EXEC_POLICY_RULES;
        for (size_t i = 0; i < n; i++) {
            if (rules[i].prefix[0] && rules[i].action != AI_EXEC_RULE_NONE) {
                s_exec_rules[s_exec_rules_count++] = rules[i];
            }
        }
    }
    pthread_mutex_unlock(&s_exec_rules_lock);
}

void
coding_exec_policy_clear_rules(void)
{
    pthread_mutex_lock(&s_exec_rules_lock);
    s_exec_rules_count = 0;
    pthread_mutex_unlock(&s_exec_rules_lock);
}

size_t
coding_exec_policy_get_rules(ai_exec_policy_rule_t* out, size_t max_rules)
{
    if (!out || max_rules == 0) {
        return 0;
    }
    pthread_mutex_lock(&s_exec_rules_lock);
    size_t n = s_exec_rules_count < max_rules ? s_exec_rules_count : max_rules;
    if (n > 0) {
        memcpy(out, s_exec_rules, n * sizeof(ai_exec_policy_rule_t));
    }
    pthread_mutex_unlock(&s_exec_rules_lock);
    return n;
}

static const char*
skip_leading_env_assignments(const char* seg)
{
    const char* p = seg;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        /* Check KEY=VALUE prefix */
        if (isalpha((unsigned char)*p) || *p == '_') {
            const char* k = p + 1;
            while (*k && (isalnum((unsigned char)*k) || *k == '_')) {
                k++;
            }
            if (*k == '=') {
                p = k + 1;
                char quote = 0;
                while (*p) {
                    if (quote) {
                        if (*p == '\\' && quote == '"' && p[1]) {
                            p += 2;
                            continue;
                        }
                        if (*p == quote) {
                            quote = 0;
                        }
                        p++;
                    } else if (*p == '\'' || *p == '"') {
                        quote = *p++;
                    } else if (*p == '\\' && p[1]) {
                        p += 2;
                    } else if (isspace((unsigned char)*p)) {
                        break;
                    } else {
                        p++;
                    }
                }
                continue;
            }
        }
        break;
    }
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

static ai_exec_rule_action_t
match_raw_segment_locked(const char* seg, char* out_just, size_t just_cap)
{
    char norm[2048];
    normalize_leading_binary(seg, norm, sizeof(norm));
    const char* p = norm[0] ? norm : skip_leading_env_assignments(seg);
    if (!p || !p[0]) {
        return AI_EXEC_RULE_NONE;
    }
    ai_exec_rule_action_t best_action = AI_EXEC_RULE_NONE;
    size_t                best_len = 0;
    const char*           best_just = NULL;
    for (size_t i = 0; i < s_exec_rules_count; i++) {
        const char* pfx = s_exec_rules[i].prefix;
        size_t      plen = strlen(pfx);
        if (plen == 0) {
            continue;
        }
        if (strncmp(p, pfx, plen) == 0 &&
            (p[plen] == '\0' || isspace((unsigned char)p[plen]))) {
            ai_exec_rule_action_t act = s_exec_rules[i].action;
            if (act > best_action || (act == best_action && plen > best_len)) {
                best_action = act;
                best_len = plen;
                best_just = s_exec_rules[i].justification;
            }
        }
    }
    if (out_just && just_cap > 0) {
        if (best_action != AI_EXEC_RULE_NONE && best_just && best_just[0]) {
            snprintf(out_just, just_cap, "%s", best_just);
        } else {
            out_just[0] = '\0';
        }
    }
    return best_action;
}

static ai_exec_rule_action_t
match_single_segment_locked(const char* seg, char* out_just, size_t just_cap)
{
    char outer_just[160] = {0};
    ai_exec_rule_action_t act = match_raw_segment_locked(seg, outer_just, sizeof(outer_just));
    char inner[2048];
    bool was_shell_c = false;
    if (unwrap_shell_wrapper(seg, inner, sizeof(inner), &was_shell_c) && inner[0]) {
        /* Scan inner command segments so `bash -c "npm publish"` still hits forbid/prompt */
        char        inner_best_just[160] = {0};
        ai_exec_rule_action_t inner_act = AI_EXEC_RULE_NONE;
        bool        saw = false;
        bool        all_allow = true;
        char        quote = 0;
        const char* q = inner;
        const char* start = inner;
        for (;;) {
            bool   at_end = (*q == '\0');
            bool   is_sep = false;
            size_t sep_len = 0;
            if (!at_end) {
                if (quote) {
                    if (*q == '\\' && quote == '"' && q[1]) {
                        q += 2;
                        continue;
                    }
                    if (*q == quote) {
                        quote = 0;
                    }
                    q++;
                    continue;
                }
                if (*q == '\\' && q[1]) {
                    q += 2;
                    continue;
                }
                if (*q == '\'' || *q == '"') {
                    quote = *q++;
                    continue;
                }
                if (q[0] == '&' && q[1] == '&') {
                    is_sep = true;
                    sep_len = 2;
                } else if (q[0] == '|' && q[1] == '|') {
                    is_sep = true;
                    sep_len = 2;
                } else if (*q == '&' && !(q > inner && (q[-1] == '>' || q[-1] == '<'))) {
                    is_sep = true;
                    sep_len = 1;
                } else if (*q == ';' || *q == '|' || *q == '\n') {
                    is_sep = true;
                    sep_len = 1;
                }
            }
            if (at_end || is_sep) {
                size_t slen = (size_t)(q - start);
                const char* ts = start;
                while (slen > 0 && isspace((unsigned char)*ts)) {
                    ts++;
                    slen--;
                }
                while (slen > 0 && isspace((unsigned char)ts[slen - 1])) {
                    slen--;
                }
                if (slen > 0) {
                    char* sbuf = (char*)malloc(slen + 1);
                    if (sbuf) {
                        memcpy(sbuf, ts, slen);
                        sbuf[slen] = '\0';
                        char sj[160] = {0};
                        ai_exec_rule_action_t sa = match_raw_segment_locked(sbuf, sj, sizeof(sj));
                        free(sbuf);
                        saw = true;
                        if (sa == AI_EXEC_RULE_FORBID) {
                            inner_act = AI_EXEC_RULE_FORBID;
                            snprintf(inner_best_just, sizeof(inner_best_just), "%s", sj);
                            break;
                        }
                        if (sa == AI_EXEC_RULE_PROMPT && inner_act < AI_EXEC_RULE_PROMPT) {
                            inner_act = AI_EXEC_RULE_PROMPT;
                            snprintf(inner_best_just, sizeof(inner_best_just), "%s", sj);
                        }
                        if (sa != AI_EXEC_RULE_ALLOW) {
                            all_allow = false;
                        }
                    }
                }
                if (at_end) {
                    break;
                }
                q += sep_len;
                start = q;
                continue;
            }
            q++;
        }
        if (inner_act == AI_EXEC_RULE_NONE && saw && all_allow && !was_shell_c) {
            inner_act = AI_EXEC_RULE_ALLOW;
        }
        /* Never downgrade FORBID/PROMPT; never auto-allow shell -c from inner alone */
        if (inner_act == AI_EXEC_RULE_FORBID ||
            (inner_act == AI_EXEC_RULE_PROMPT && act < AI_EXEC_RULE_PROMPT) ||
            (inner_act == AI_EXEC_RULE_ALLOW && act == AI_EXEC_RULE_NONE && !was_shell_c)) {
            act = inner_act;
            if (inner_best_just[0]) {
                snprintf(outer_just, sizeof(outer_just), "%s", inner_best_just);
            }
        }
    }
    if (out_just && just_cap > 0) {
        snprintf(out_just, just_cap, "%s", outer_just);
    }
    return act;
}

ai_exec_rule_action_t
coding_exec_policy_match_rule_ex(const char* command,
                                 char*       out_justification,
                                 size_t      just_cap)
{
    if (out_justification && just_cap > 0) {
        out_justification[0] = '\0';
    }
    if (!command || !command[0]) {
        return AI_EXEC_RULE_NONE;
    }
    bool        saw_segment = false;
    bool        all_allow = true;
    bool        any_prompt = false;
    bool        any_forbid = false;
    char        forbid_just[160] = {0};
    char        prompt_just[160] = {0};
    char        allow_just[160] = {0};
    char        quote = 0;
    const char* p = command;
    const char* seg_start = command;

    pthread_mutex_lock(&s_exec_rules_lock);
    for (;;) {
        bool   at_end = (*p == '\0');
        bool   is_sep = false;
        size_t sep_len = 0;

        if (!at_end) {
            if (quote) {
                if (*p == '\\' && quote == '"' && p[1]) {
                    p += 2;
                    continue;
                }
                if (*p == quote) {
                    quote = 0;
                }
                p++;
                continue;
            }
            if (*p == '\\' && p[1]) {
                p += 2;
                continue;
            }
            if (*p == '\'' || *p == '"') {
                quote = *p++;
                continue;
            }
            if (p[0] == '&' && p[1] == '&') {
                is_sep = true;
                sep_len = 2;
            } else if (p[0] == '|' && p[1] == '|') {
                is_sep = true;
                sep_len = 2;
            } else if (*p == '&' && !(p > command && (p[-1] == '>' || p[-1] == '<'))) {
                is_sep = true;
                sep_len = 1;
            } else if (*p == ';' || *p == '|' || *p == '\n') {
                is_sep = true;
                sep_len = 1;
            }
        }

        if (at_end || is_sep) {
            size_t slen = (size_t)(p - seg_start);
            while (slen > 0 && isspace((unsigned char)seg_start[slen - 1])) {
                slen--;
            }
            const char* ts = seg_start;
            while (slen > 0 && isspace((unsigned char)*ts)) {
                ts++;
                slen--;
            }
            if (slen > 0) {
                char* seg = (char*)malloc(slen + 1);
                if (seg) {
                    memcpy(seg, ts, slen);
                    seg[slen] = '\0';
                    char                  seg_just[160] = {0};
                    ai_exec_rule_action_t act =
                        match_single_segment_locked(seg, seg_just, sizeof(seg_just));
                    free(seg);
                    saw_segment = true;
                    if (act == AI_EXEC_RULE_FORBID) {
                        any_forbid = true;
                        snprintf(forbid_just, sizeof(forbid_just), "%s", seg_just);
                        break;
                    }
                    if (act == AI_EXEC_RULE_PROMPT) {
                        any_prompt = true;
                        if (!prompt_just[0] && seg_just[0]) {
                            snprintf(prompt_just, sizeof(prompt_just), "%s", seg_just);
                        }
                    }
                    if (act == AI_EXEC_RULE_ALLOW && !allow_just[0] && seg_just[0]) {
                        snprintf(allow_just, sizeof(allow_just), "%s", seg_just);
                    }
                    if (act != AI_EXEC_RULE_ALLOW) {
                        all_allow = false;
                    }
                }
            }
            if (at_end) {
                break;
            }
            p += sep_len;
            seg_start = p;
            continue;
        }
        p++;
    }
    pthread_mutex_unlock(&s_exec_rules_lock);

    if (any_forbid) {
        if (out_justification && just_cap > 0) {
            snprintf(out_justification, just_cap, "%s", forbid_just);
        }
        return AI_EXEC_RULE_FORBID;
    }
    if (any_prompt) {
        if (out_justification && just_cap > 0) {
            snprintf(out_justification, just_cap, "%s", prompt_just);
        }
        return AI_EXEC_RULE_PROMPT;
    }
    if (saw_segment && all_allow) {
        if (out_justification && just_cap > 0) {
            snprintf(out_justification, just_cap, "%s", allow_just);
        }
        return AI_EXEC_RULE_ALLOW;
    }
    return AI_EXEC_RULE_NONE;
}

ai_exec_rule_action_t
coding_exec_policy_match_rule(const char* command)
{
    return coding_exec_policy_match_rule_ex(command, NULL, 0);
}

/* -------------------------------------------------------------------------- */
/* Codex Starlark-subset .rules parser (prefix_rule)                          */
/* -------------------------------------------------------------------------- */

static void
rules_skip_ws_and_comments(const char** pp)
{
    const char* p = *pp;
    while (*p) {
        if (isspace((unsigned char)*p)) {
            p++;
            continue;
        }
        if (*p == '#') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        break;
    }
    *pp = p;
}

static bool
rules_parse_quoted_string(const char** pp, char* out, size_t cap)
{
    rules_skip_ws_and_comments(pp);
    const char* p = *pp;
    if (*p != '"' && *p != '\'') {
        return false;
    }
    char   q = *p++;
    size_t pos = 0;
    while (*p && *p != q) {
        char ch = *p++;
        if (ch == '\\' && *p) {
            char esc = *p++;
            if (esc == 'n') {
                ch = '\n';
            } else if (esc == 't') {
                ch = '\t';
            } else {
                ch = esc;
            }
        }
        if (out && pos + 1 < cap) {
            out[pos++] = ch;
        }
    }
    if (*p != q) {
        return false;
    }
    p++;
    if (out && cap > 0) {
        out[pos] = '\0';
    }
    *pp = p;
    return true;
}

static void
rules_skip_balanced_brackets(const char** pp)
{
    const char* p = *pp;
    if (*p != '[') {
        return;
    }
    int  depth = 0;
    char quote = 0;
    while (*p) {
        if (quote) {
            if (*p == '\\' && p[1]) {
                p += 2;
                continue;
            }
            if (*p == quote) {
                quote = 0;
            }
            p++;
            continue;
        }
        if (*p == '#') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        if (*p == '"' || *p == '\'') {
            quote = *p++;
            continue;
        }
        if (*p == '[') {
            depth++;
        } else if (*p == ']') {
            depth--;
            if (depth == 0) {
                p++;
                break;
            }
        }
        p++;
    }
    *pp = p;
}

static int
rules_filename_cmp(const void* a, const void* b)
{
    const char* const* sa = (const char* const*)a;
    const char* const* sb = (const char* const*)b;
    return strcmp(*sa, *sb);
}

size_t
coding_exec_policy_parse_rules_file(const char*            path,
                                    ai_exec_policy_rule_t* out_rules,
                                    size_t                 max_rules)
{
    if (!path || !path[0] || !out_rules || max_rules == 0) {
        return 0;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return 0;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 512 * 1024) {
        fclose(fp);
        return 0;
    }
    char* buf = (char*)malloc((size_t)st.st_size + 1);
    if (!buf) {
        fclose(fp);
        return 0;
    }
    size_t nread = fread(buf, 1, (size_t)st.st_size, fp);
    fclose(fp);
    buf[nread] = '\0';

    size_t      added = 0;
    const char* p = buf;
    while (*p && added < max_rules) {
        rules_skip_ws_and_comments(&p);
        if (!*p) {
            break;
        }
        if (strncmp(p, "prefix_rule", 11) == 0 &&
            !(isalnum((unsigned char)p[11]) || p[11] == '_')) {
            p += 11;
            rules_skip_ws_and_comments(&p);
            if (*p != '(') {
                continue;
            }
            p++;

            char                  combos[32][128];
            size_t                combo_count = 0;
            ai_exec_rule_action_t action = AI_EXEC_RULE_NONE;
            char                  justification[160] = {0};

            while (*p) {
                rules_skip_ws_and_comments(&p);
                if (*p == ')') {
                    p++;
                    break;
                }
                if (*p == ',') {
                    p++;
                    continue;
                }
                /* Parse keyword identifier */
                const char* kstart = p;
                while (*p && (isalnum((unsigned char)*p) || *p == '_')) {
                    p++;
                }
                size_t klen = (size_t)(p - kstart);
                if (klen == 0) {
                    p++;
                    continue;
                }
                char key[64] = {0};
                if (klen < sizeof(key)) {
                    memcpy(key, kstart, klen);
                }
                rules_skip_ws_and_comments(&p);
                if (*p != '=') {
                    continue;
                }
                p++;
                rules_skip_ws_and_comments(&p);

                if (strcmp(key, "pattern") == 0 && *p == '[') {
                    p++;
                    combo_count = 1;
                    combos[0][0] = '\0';
                    while (*p) {
                        rules_skip_ws_and_comments(&p);
                        if (*p == ']') {
                            p++;
                            break;
                        }
                        if (*p == ',') {
                            p++;
                            continue;
                        }
                        char   alts[16][64];
                        size_t alt_cnt = 0;
                        if (*p == '[') {
                            p++;
                            while (*p) {
                                rules_skip_ws_and_comments(&p);
                                if (*p == ']') {
                                    p++;
                                    break;
                                }
                                if (*p == ',') {
                                    p++;
                                    continue;
                                }
                                char s[64] = {0};
                                if (!rules_parse_quoted_string(&p, s, sizeof(s))) {
                                    break;
                                }
                                if (s[0] && alt_cnt < 16) {
                                    snprintf(alts[alt_cnt++], sizeof(alts[0]), "%s", s);
                                }
                            }
                        } else if (*p == '"' || *p == '\'') {
                            char s[64] = {0};
                            if (rules_parse_quoted_string(&p, s, sizeof(s)) && s[0]) {
                                snprintf(alts[alt_cnt++], sizeof(alts[0]), "%s", s);
                            }
                        } else {
                            break;
                        }
                        if (alt_cnt == 0) {
                            continue;
                        }
                        char   next_combos[32][128];
                        size_t next_cnt = 0;
                        for (size_t ci = 0; ci < combo_count && next_cnt < 32; ci++) {
                            size_t clen = strnlen(combos[ci], sizeof(combos[0]) - 1);
                            for (size_t ai = 0; ai < alt_cnt && next_cnt < 32; ai++) {
                                size_t alen = strnlen(alts[ai], sizeof(alts[0]) - 1);
                                char*  dst = next_combos[next_cnt++];
                                size_t dpos = 0;
                                if (clen > 0) {
                                    size_t copy_c = clen < sizeof(next_combos[0]) - 1 ? clen : sizeof(next_combos[0]) - 1;
                                    memcpy(dst, combos[ci], copy_c);
                                    dpos = copy_c;
                                    if (dpos + 1 < sizeof(next_combos[0])) {
                                        dst[dpos++] = ' ';
                                    }
                                }
                                size_t rem = (dpos + 1 < sizeof(next_combos[0])) ? (sizeof(next_combos[0]) - 1 - dpos) : 0;
                                size_t copy_a = alen < rem ? alen : rem;
                                if (copy_a > 0) {
                                    memcpy(dst + dpos, alts[ai], copy_a);
                                    dpos += copy_a;
                                }
                                dst[dpos] = '\0';
                            }
                        }
                        combo_count = next_cnt;
                        for (size_t ci = 0; ci < combo_count; ci++) {
                            memcpy(combos[ci], next_combos[ci], sizeof(combos[0]));
                            combos[ci][sizeof(combos[0]) - 1] = '\0';
                        }
                    }
                } else if (strcmp(key, "decision") == 0) {
                    char dec[32] = {0};
                    if (rules_parse_quoted_string(&p, dec, sizeof(dec))) {
                        if (strcasecmp(dec, "allow") == 0) {
                            action = AI_EXEC_RULE_ALLOW;
                        } else if (strcasecmp(dec, "prompt") == 0) {
                            action = AI_EXEC_RULE_PROMPT;
                        } else if (strcasecmp(dec, "forbidden") == 0 ||
                                   strcasecmp(dec, "forbid") == 0) {
                            action = AI_EXEC_RULE_FORBID;
                        }
                    }
                } else if (strcmp(key, "justification") == 0) {
                    (void)rules_parse_quoted_string(&p, justification, sizeof(justification));
                } else if (*p == '[') {
                    rules_skip_balanced_brackets(&p);
                } else if (*p == '"' || *p == '\'') {
                    char dummy[8];
                    (void)rules_parse_quoted_string(&p, dummy, sizeof(dummy));
                }
            }

            if (action != AI_EXEC_RULE_NONE && combo_count > 0) {
                for (size_t ci = 0; ci < combo_count && added < max_rules; ci++) {
                    if (!combos[ci][0]) {
                        continue;
                    }
                    memcpy(out_rules[added].prefix,
                           combos[ci],
                           sizeof(out_rules[added].prefix) - 1);
                    out_rules[added].prefix[sizeof(out_rules[added].prefix) - 1] = '\0';
                    out_rules[added].action = action;
                    snprintf(out_rules[added].justification,
                             sizeof(out_rules[added].justification),
                             "%s",
                             justification);
                    added++;
                }
            }
            continue;
        }
        /* Advance to next line if unrecognized token */
        while (*p && *p != '\n') {
            p++;
        }
    }

    free(buf);
    return added;
}

static size_t
rules_parse_example_list(const char** pp, char out_cmds[][256], size_t max_cmds)
{
    size_t cnt = 0;
    const char* p = *pp;
    if (*p != '[') {
        return 0;
    }
    p++;
    while (*p) {
        rules_skip_ws_and_comments(&p);
        if (*p == ']') {
            p++;
            break;
        }
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == '"' || *p == '\'') {
            char cmd[256] = {0};
            if (!rules_parse_quoted_string(&p, cmd, sizeof(cmd))) {
                break;
            }
            if (cmd[0] && cnt < max_cmds) {
                snprintf(out_cmds[cnt++], 256, "%s", cmd);
            }
        } else if (*p == '[') {
            p++;
            char   cmd[256] = {0};
            size_t pos = 0;
            while (*p) {
                rules_skip_ws_and_comments(&p);
                if (*p == ']') {
                    p++;
                    break;
                }
                if (*p == ',') {
                    p++;
                    continue;
                }
                char tok[128] = {0};
                if (!rules_parse_quoted_string(&p, tok, sizeof(tok))) {
                    break;
                }
                if (tok[0]) {
                    if (pos > 0 && pos + 1 < sizeof(cmd)) {
                        cmd[pos++] = ' ';
                    }
                    size_t tlen = strlen(tok);
                    size_t rem = sizeof(cmd) - 1 - pos;
                    size_t take = tlen < rem ? tlen : rem;
                    if (take > 0) {
                        memcpy(cmd + pos, tok, take);
                        pos += take;
                    }
                    cmd[pos] = '\0';
                }
            }
            if (cmd[0] && cnt < max_cmds) {
                snprintf(out_cmds[cnt++], 256, "%s", cmd);
            }
        } else {
            break;
        }
    }
    *pp = p;
    return cnt;
}

static bool
rule_combos_match_command(char combos[][128], size_t combo_count, const char* cmd)
{
    char norm[2048];
    normalize_leading_binary(cmd, norm, sizeof(norm));
    const char* p = norm[0] ? norm : skip_leading_env_assignments(cmd);
    if (!p || !p[0]) {
        return false;
    }
    for (size_t i = 0; i < combo_count; i++) {
        const char* pfx = combos[i];
        size_t      plen = strlen(pfx);
        if (plen == 0) {
            continue;
        }
        if (strncmp(p, pfx, plen) == 0 &&
            (p[plen] == '\0' || isspace((unsigned char)p[plen]))) {
            return true;
        }
    }
    return false;
}

int
coding_exec_policy_validate_rules_file(const char* path,
                                       size_t*     out_rules,
                                       size_t*     out_passed,
                                       size_t*     out_failed,
                                       char*       err_buf,
                                       size_t      err_cap)
{
    if (out_rules) *out_rules = 0;
    if (out_passed) *out_passed = 0;
    if (out_failed) *out_failed = 0;
    if (err_buf && err_cap > 0) err_buf[0] = '\0';
    if (!path || !path[0]) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "rules file path is empty");
        return -1;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "cannot open rules file: %s", path);
        return -1;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        st.st_size > 512 * 1024) {
        fclose(fp);
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "invalid or oversized rules file: %s", path);
        return -1;
    }
    char* buf = (char*)malloc((size_t)st.st_size + 1);
    if (!buf) {
        fclose(fp);
        return -1;
    }
    size_t nread = fread(buf, 1, (size_t)st.st_size, fp);
    fclose(fp);
    buf[nread] = '\0';

    size_t      rules_cnt = 0;
    size_t      passed = 0;
    size_t      failed = 0;
    const char* p = buf;
    while (*p) {
        rules_skip_ws_and_comments(&p);
        if (!*p) {
            break;
        }
        if (strncmp(p, "prefix_rule", 11) == 0 &&
            !(isalnum((unsigned char)p[11]) || p[11] == '_')) {
            p += 11;
            rules_skip_ws_and_comments(&p);
            if (*p != '(') {
                failed++;
                if (err_buf && err_cap > 0 && !err_buf[0]) {
                    snprintf(err_buf, err_cap, "expected '(' after prefix_rule in %s", path);
                }
                continue;
            }
            p++;
            char                  combos[32][128];
            size_t                combo_count = 0;
            ai_exec_rule_action_t action = AI_EXEC_RULE_NONE;
            char                  match_cmds[32][256];
            size_t                match_cnt = 0;
            char                  not_match_cmds[32][256];
            size_t                not_match_cnt = 0;

            while (*p) {
                rules_skip_ws_and_comments(&p);
                if (*p == ')') {
                    p++;
                    break;
                }
                if (*p == ',') {
                    p++;
                    continue;
                }
                const char* kstart = p;
                while (*p && (isalnum((unsigned char)*p) || *p == '_')) {
                    p++;
                }
                size_t klen = (size_t)(p - kstart);
                if (klen == 0) {
                    p++;
                    continue;
                }
                char key[64] = {0};
                if (klen < sizeof(key)) {
                    memcpy(key, kstart, klen);
                }
                rules_skip_ws_and_comments(&p);
                if (*p != '=') {
                    continue;
                }
                p++;
                rules_skip_ws_and_comments(&p);

                if (strcmp(key, "pattern") == 0 && *p == '[') {
                    p++;
                    combo_count = 1;
                    combos[0][0] = '\0';
                    while (*p) {
                        rules_skip_ws_and_comments(&p);
                        if (*p == ']') {
                            p++;
                            break;
                        }
                        if (*p == ',') {
                            p++;
                            continue;
                        }
                        char   alts[16][64];
                        size_t alt_cnt = 0;
                        if (*p == '[') {
                            p++;
                            while (*p) {
                                rules_skip_ws_and_comments(&p);
                                if (*p == ']') {
                                    p++;
                                    break;
                                }
                                if (*p == ',') {
                                    p++;
                                    continue;
                                }
                                char s[64] = {0};
                                if (!rules_parse_quoted_string(&p, s, sizeof(s))) {
                                    break;
                                }
                                if (s[0] && alt_cnt < 16) {
                                    snprintf(alts[alt_cnt++], sizeof(alts[0]), "%s", s);
                                }
                            }
                        } else if (*p == '"' || *p == '\'') {
                            char s[64] = {0};
                            if (rules_parse_quoted_string(&p, s, sizeof(s)) && s[0]) {
                                snprintf(alts[alt_cnt++], sizeof(alts[0]), "%s", s);
                            }
                        } else {
                            break;
                        }
                        if (alt_cnt == 0) {
                            continue;
                        }
                        char   next_combos[32][128];
                        size_t next_cnt = 0;
                        for (size_t ci = 0; ci < combo_count && next_cnt < 32; ci++) {
                            size_t clen = strnlen(combos[ci], sizeof(combos[0]) - 1);
                            for (size_t ai = 0; ai < alt_cnt && next_cnt < 32; ai++) {
                                size_t alen = strnlen(alts[ai], sizeof(alts[0]) - 1);
                                char*  dst = next_combos[next_cnt++];
                                size_t dpos = 0;
                                if (clen > 0) {
                                    size_t copy_c = clen < sizeof(next_combos[0]) - 1 ? clen : sizeof(next_combos[0]) - 1;
                                    memcpy(dst, combos[ci], copy_c);
                                    dpos = copy_c;
                                    if (dpos + 1 < sizeof(next_combos[0])) {
                                        dst[dpos++] = ' ';
                                    }
                                }
                                size_t rem = (dpos + 1 < sizeof(next_combos[0])) ? (sizeof(next_combos[0]) - 1 - dpos) : 0;
                                size_t copy_a = alen < rem ? alen : rem;
                                if (copy_a > 0) {
                                    memcpy(dst + dpos, alts[ai], copy_a);
                                    dpos += copy_a;
                                }
                                dst[dpos] = '\0';
                            }
                        }
                        combo_count = next_cnt;
                        for (size_t ci = 0; ci < combo_count; ci++) {
                            memcpy(combos[ci], next_combos[ci], sizeof(combos[0]));
                            combos[ci][sizeof(combos[0]) - 1] = '\0';
                        }
                    }
                } else if (strcmp(key, "decision") == 0) {
                    char dec[32] = {0};
                    if (rules_parse_quoted_string(&p, dec, sizeof(dec))) {
                        if (strcasecmp(dec, "allow") == 0) action = AI_EXEC_RULE_ALLOW;
                        else if (strcasecmp(dec, "prompt") == 0) action = AI_EXEC_RULE_PROMPT;
                        else if (strcasecmp(dec, "forbidden") == 0 || strcasecmp(dec, "forbid") == 0) action = AI_EXEC_RULE_FORBID;
                    }
                } else if (strcmp(key, "match") == 0 && *p == '[') {
                    match_cnt = rules_parse_example_list(&p, match_cmds, 32);
                } else if (strcmp(key, "not_match") == 0 && *p == '[') {
                    not_match_cnt = rules_parse_example_list(&p, not_match_cmds, 32);
                } else if (*p == '[') {
                    rules_skip_balanced_brackets(&p);
                } else if (*p == '"' || *p == '\'') {
                    char dummy[8];
                    (void)rules_parse_quoted_string(&p, dummy, sizeof(dummy));
                }
            }

            if (action == AI_EXEC_RULE_NONE || combo_count == 0 || !combos[0][0]) {
                failed++;
                if (err_buf && err_cap > 0 && !err_buf[0]) {
                    snprintf(err_buf, err_cap, "invalid prefix_rule (missing pattern or decision) in %s", path);
                }
                continue;
            }
            rules_cnt++;
            for (size_t mi = 0; mi < match_cnt; mi++) {
                if (rule_combos_match_command(combos, combo_count, match_cmds[mi])) {
                    passed++;
                } else {
                    failed++;
                    if (err_buf && err_cap > 0 && !err_buf[0]) {
                        snprintf(err_buf,
                                 err_cap,
                                 "match failed in %s: '%s' did not match rule '%s'",
                                 path,
                                 match_cmds[mi],
                                 combos[0]);
                    }
                }
            }
            for (size_t ni = 0; ni < not_match_cnt; ni++) {
                if (!rule_combos_match_command(combos, combo_count, not_match_cmds[ni])) {
                    passed++;
                } else {
                    failed++;
                    if (err_buf && err_cap > 0 && !err_buf[0]) {
                        snprintf(err_buf,
                                 err_cap,
                                 "not_match failed in %s: '%s' unexpectedly matched rule '%s'",
                                 path,
                                 not_match_cmds[ni],
                                 combos[0]);
                    }
                }
            }
            continue;
        }
        while (*p && *p != '\n') {
            p++;
        }
    }
    free(buf);
    if (out_rules) *out_rules = rules_cnt;
    if (out_passed) *out_passed = passed;
    if (out_failed) *out_failed = failed;
    return (failed == 0) ? 0 : -1;
}

size_t
coding_exec_policy_load_rules_dir(const char*            dir_path,
                                  ai_exec_policy_rule_t* out_rules,
                                  size_t                 max_rules)
{
    if (!dir_path || !dir_path[0] || !out_rules || max_rules == 0) {
        return 0;
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return 0;
    }
    char*  names[64];
    size_t nfiles = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL && nfiles < 64) {
        size_t len = strlen(ent->d_name);
        if (len > 6 && strcmp(ent->d_name + len - 6, ".rules") == 0) {
            names[nfiles] = strdup(ent->d_name);
            if (names[nfiles]) {
                nfiles++;
            }
        }
    }
    closedir(d);

    if (nfiles > 1) {
        qsort(names, nfiles, sizeof(char*), rules_filename_cmp);
    }

    size_t total = 0;
    for (size_t i = 0; i < nfiles && total < max_rules; i++) {
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir_path, names[i]) < (int)sizeof(full)) {
            total += coding_exec_policy_parse_rules_file(
                full, out_rules + total, max_rules - total);
        }
    }
    for (size_t i = 0; i < nfiles; i++) {
        free(names[i]);
    }
    return total;
}

static bool
has_redirection_or_subshell(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    return strpbrk(command, "><`\n") != NULL || strstr(command, "$(") != NULL;
}

void
coding_exec_policy_evaluate(const char*                  tool_name,
                            const csilk_json_t*          args,
                            ai_sandbox_mode_t            sandbox_mode,
                            ai_approval_policy_t         policy,
                            ai_approval_session_cache_t* cache,
                            coding_exec_policy_eval_t*   out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!tool_name || !tool_name[0]) {
        return;
    }

    if (strcmp(tool_name, "read_file") == 0 || strcmp(tool_name, "list_dir") == 0 ||
        strcmp(tool_name, "search_files") == 0 || strcmp(tool_name, "find_files") == 0 ||
        strcmp(tool_name, "file_outline") == 0 ||
        strcmp(tool_name, "update_plan") == 0 || strcmp(tool_name, "shell_poll") == 0 ||
        strcmp(tool_name, "shell_stop") == 0 || strcmp(tool_name, "view_image") == 0 ||
        strcmp(tool_name, "delegate_task") == 0 ||
        strcmp(tool_name, "spawn_agent") == 0 ||
        strcmp(tool_name, "send_to_agent") == 0 ||
        strcmp(tool_name, "wait_agent") == 0 ||
        strcmp(tool_name, "list_agents") == 0 ||
        strcmp(tool_name, "close_agent") == 0 ||
        strcmp(tool_name, "request_user_input") == 0 ||
        strcmp(tool_name, "list_mcp_resources") == 0 ||
        strcmp(tool_name, "read_mcp_resource") == 0) {
        out->is_safe_readonly = true;
        return;
    }

    if (strcmp(tool_name, "apply_patch") == 0) {
        const char* verify_cmd = args ? csilk_json_get_string(args, "verify") : NULL;
        snprintf(out->prefix_key, sizeof(out->prefix_key), "apply_patch");
        if (sandbox_mode == AI_SANDBOX_READ_ONLY) {
            return; /* tool itself returns explicit read-only sandbox error */
        }
        if (verify_cmd && verify_cmd[0]) {
            csilk_json_t* v_args = csilk_json_object();
            csilk_json_add_string(v_args, "command", verify_cmd);
            coding_exec_policy_eval_t v_ev;
            coding_exec_policy_evaluate(
                "shell_exec", v_args, sandbox_mode, policy, cache, &v_ev);
            csilk_json_free(v_args);
            if (v_ev.matched_rule == AI_EXEC_RULE_FORBID) {
                out->matched_rule = AI_EXEC_RULE_FORBID;
                out->needs_approval = true;
                out->is_dangerous = v_ev.is_dangerous;
                out->prefix_key[0] = '\0';
                snprintf(out->reason,
                         sizeof(out->reason),
                         "%s",
                         v_ev.reason[0] ? v_ev.reason
                                        : "apply_patch verify command forbidden by exec_policy");
                return;
            }
            if (v_ev.needs_approval || v_ev.is_dangerous) {
                out->needs_approval = true;
                out->is_dangerous = v_ev.is_dangerous;
                out->prefix_key[0] = '\0';
                snprintf(out->reason,
                         sizeof(out->reason),
                         "apply_patch with verify command: %.180s",
                         v_ev.reason[0] ? v_ev.reason : verify_cmd);
                return;
            }
        }
        if (policy == AI_APPROVAL_NEVER || policy == AI_APPROVAL_ON_FAILURE) {
            return;
        }
        if (cache && ai_approval_session_cache_contains(cache, "apply_patch")) {
            return;
        }
        out->needs_approval = true;
        snprintf(out->reason, sizeof(out->reason), "Modify workspace file via apply_patch");
        return;
    }

    if (strcmp(tool_name, "run_checks") == 0) {
        const csilk_json_t* cmds = args ? csilk_json_get_array(args, "commands") : NULL;
        const csilk_json_t* batch_an = args ? csilk_json_get(args, "allow_network") : NULL;
        const char*         batch_just = args ? csilk_json_get_string(args, "justification") : NULL;
        if (!cmds || !csilk_json_is_array(cmds) || csilk_json_array_size(cmds) == 0) {
            out->is_safe_readonly = false;
            out->needs_approval = (policy != AI_APPROVAL_NEVER);
            snprintf(out->reason, sizeof(out->reason), "Execute batch checks via run_checks");
            return;
        }
        size_t n = csilk_json_array_size(cmds);
        bool   all_safe = true;
        bool   any_danger = false;
        bool   any_approval = false;
        char   first_reason[256] = {0};
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* entry = csilk_json_array_get(cmds, i);
            const char*         cmd = (entry && csilk_json_is_object(entry))
                                          ? csilk_json_get_string(entry, "command")
                                          : NULL;
            if (!cmd || !cmd[0]) {
                continue;
            }
            csilk_json_t* sub_args = csilk_json_object();
            csilk_json_add_string(sub_args, "command", cmd);
            if (batch_an) {
                csilk_json_add_bool(sub_args, "allow_network", csilk_json_as_bool(batch_an, false));
            }
            if (batch_just && batch_just[0]) {
                csilk_json_add_string(sub_args, "justification", batch_just);
            }
            coding_exec_policy_eval_t sub_ev;
            coding_exec_policy_evaluate(
                "shell_exec", sub_args, sandbox_mode, policy, cache, &sub_ev);
            csilk_json_free(sub_args);
            if (sub_ev.matched_rule == AI_EXEC_RULE_FORBID) {
                out->matched_rule = AI_EXEC_RULE_FORBID;
                out->needs_approval = true;
                out->is_dangerous = sub_ev.is_dangerous;
                out->is_safe_readonly = false;
                out->prefix_key[0] = '\0';
                snprintf(out->reason,
                         sizeof(out->reason),
                         "%s",
                         sub_ev.reason[0] ? sub_ev.reason
                                          : "Command in run_checks forbidden by exec_policy");
                return;
            }
            if (!sub_ev.is_safe_readonly) {
                all_safe = false;
            }
            if (sub_ev.is_dangerous) {
                any_danger = true;
            }
            if (sub_ev.needs_approval) {
                any_approval = true;
                if (!first_reason[0] && sub_ev.reason[0]) {
                    snprintf(first_reason, sizeof(first_reason), "%s", sub_ev.reason);
                }
            }
        }
        out->prefix_key[0] = '\0';
        out->is_safe_readonly = all_safe;
        out->is_dangerous = any_danger;
        out->needs_approval = any_approval;
        if (any_approval) {
            snprintf(out->reason,
                     sizeof(out->reason),
                     "%s",
                     first_reason[0] ? first_reason : "Execute batch checks via run_checks");
        }
        return;
    }

    if (strcmp(tool_name, "shell_exec") == 0 || strcmp(tool_name, "shell_start") == 0) {
        const char* cmd = args ? csilk_json_get_string(args, "command") : NULL;
        const char* sp = args ? csilk_json_get_string(args, "sandbox_permissions") : NULL;
        const char* arg_just = args ? csilk_json_get_string(args, "justification") : NULL;
        bool        req_escalated = (sp && strcmp(sp, "require_escalated") == 0);
        bool        allow_net = args ? (csilk_json_get_bool(args, "allow_network") != 0) : false;
        bool        chained = command_has_shell_chaining(cmd);
        bool        has_redir = has_redirection_or_subshell(cmd);
        char        prefix[96] = {0};
        out->is_chained = chained;
        if (!chained && !req_escalated) {
            extract_command_prefix(cmd, prefix, sizeof(prefix));
            snprintf(out->prefix_key, sizeof(out->prefix_key), "shell:%s", prefix[0] ? prefix : "cmd");
        }

        ai_exec_rule_action_t ract =
            coding_exec_policy_match_rule_ex(cmd, out->justification, sizeof(out->justification));
        if (arg_just && arg_just[0] && !out->justification[0]) {
            snprintf(out->justification, sizeof(out->justification), "%s", arg_just);
        }
        out->matched_rule = ract;
        out->is_dangerous = allow_net || req_escalated || is_dangerous_command(cmd);
        out->is_safe_readonly = is_safe_readonly_command(cmd);

        if (ract == AI_EXEC_RULE_FORBID) {
            out->needs_approval = true;
            snprintf(out->reason,
                     sizeof(out->reason),
                     "%s",
                     out->justification[0] ? out->justification
                                           : "Command forbidden by exec_policy rule");
            return;
        }

        if (policy == AI_APPROVAL_NEVER) {
            if (req_escalated && sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
                out->prefix_key[0] = '\0';
                snprintf(out->reason,
                         sizeof(out->reason),
                         "require_escalated is forbidden under approval_policy=never");
            }
            return;
        }

        if (req_escalated) {
            out->prefix_key[0] = '\0';
            out->needs_approval = true;
            snprintf(out->reason,
                     sizeof(out->reason),
                     "%s",
                     (arg_just && arg_just[0])
                         ? arg_just
                         : "Shell command requests escalated unsandboxed execution");
            return;
        }

        if (ract == AI_EXEC_RULE_PROMPT) {
            out->needs_approval = true;
            snprintf(out->reason,
                     sizeof(out->reason),
                     "%s",
                     out->justification[0] ? out->justification
                                           : "Approval required by exec_policy rule");
            return;
        }

        if (out->is_dangerous) {
            out->needs_approval = true;
            const char* base = allow_net ? "Shell command requests network access"
                                         : "Potentially destructive or networked shell command";
            if (arg_just && arg_just[0]) {
                snprintf(out->reason, sizeof(out->reason), "%s (%s)", base, arg_just);
            } else {
                snprintf(out->reason, sizeof(out->reason), "%s", base);
            }
            return;
        }

        if (ract == AI_EXEC_RULE_ALLOW && !has_redir && !chained) {
            return;
        }

        if (out->is_safe_readonly && policy != AI_APPROVAL_UNTRUSTED) {
            return;
        }

        if (policy == AI_APPROVAL_ON_FAILURE) {
            return;
        }

        if (!chained && cache && out->prefix_key[0] &&
            ai_approval_session_cache_contains(cache, out->prefix_key)) {
            return;
        }

        out->needs_approval = true;
        const char* base = out->is_safe_readonly ? "Untrusted approval policy requires confirmation"
                                                 : "Execute mutating shell command";
        if (arg_just && arg_just[0]) {
            snprintf(out->reason, sizeof(out->reason), "%s (%s)", base, arg_just);
        } else {
            snprintf(out->reason, sizeof(out->reason), "%s", base);
        }
    }
}

bool
coding_exec_policy_needs_approval(const char*                  tool_name,
                                  const csilk_json_t*          args,
                                  ai_sandbox_mode_t            sandbox_mode,
                                  ai_approval_policy_t         policy,
                                  ai_approval_session_cache_t* cache,
                                  char*                        out_prefix_key,
                                  size_t                       key_cap,
                                  char*                        out_reason,
                                  size_t                       reason_cap)
{
    coding_exec_policy_eval_t ev;
    coding_exec_policy_evaluate(tool_name, args, sandbox_mode, policy, cache, &ev);
    if (out_prefix_key && key_cap > 0) {
        snprintf(out_prefix_key, key_cap, "%s", ev.prefix_key);
    }
    if (out_reason && reason_cap > 0) {
        snprintf(out_reason, reason_cap, "%s", ev.reason);
    }
    return ev.needs_approval;
}
