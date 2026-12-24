#include "services/ai/coding/sandbox/coding_sandbox.h"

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

extern char** environ;

static pthread_once_t s_bwrap_once = PTHREAD_ONCE_INIT;
static bool           s_bwrap_ok = false;
static bool           s_bwrap_unshare_pid = false;
static bool           s_bwrap_unshare_ipc = false;
static bool           s_bwrap_cap_drop = false;

static bool
run_bwrap_probe(bool with_unshare_pid, bool with_cap_drop, bool with_unshare_ipc)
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
        const char* argv[20];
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
        if (with_unshare_ipc) {
            argv[idx++] = "--unshare-ipc";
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
    s_bwrap_ok = run_bwrap_probe(false, false, false);
    s_bwrap_unshare_pid = s_bwrap_ok ? run_bwrap_probe(true, false, false) : false;
    s_bwrap_unshare_ipc = s_bwrap_ok ? run_bwrap_probe(false, false, true) : false;
    s_bwrap_cap_drop = s_bwrap_ok ? run_bwrap_probe(false, true, false) : false;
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
coding_bwrap_unshare_ipc_available(void)
{
    pthread_once(&s_bwrap_once, probe_bwrap_once);
    return s_bwrap_unshare_ipc;
}

bool
coding_bwrap_cap_drop_available(void)
{
    pthread_once(&s_bwrap_once, probe_bwrap_once);
    return s_bwrap_cap_drop;
}

void
coding_sandbox_apply_child_hardening(ai_sandbox_mode_t sandbox_mode)
{
#ifdef __linux__
    if (sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
        struct rlimit rl = {0, 0};
        (void)setrlimit(RLIMIT_CORE, &rl);
        (void)prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    }
#else
    (void)sandbox_mode;
#endif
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
    uint64_t pty_dev_rw = fs_file_rw;
    uint64_t pty_dir_rw = fs_read | fs_write;
#ifndef PICO_LL_FS_IOCTL_DEV
#define PICO_LL_FS_IOCTL_DEV (1ULL << 15)
#endif
    if (abi >= 5) {
        fs_write |= PICO_LL_FS_IOCTL_DEV;
        if (allow_pty) {
            pty_dev_rw |= PICO_LL_FS_IOCTL_DEV;
            pty_dir_rw |= PICO_LL_FS_IOCTL_DEV;
        }
    }

    struct {
        uint64_t handled_access_fs;
        uint64_t handled_access_net;
        uint64_t scoped;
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
        attr_sz = sizeof(uint64_t) * 2;
    }
    if (abi >= 6) {
#ifndef PICO_LL_SCOPE_ABSTRACT_UNIX_SOCKET
#define PICO_LL_SCOPE_ABSTRACT_UNIX_SOCKET (1ULL << 0)
#define PICO_LL_SCOPE_SIGNAL               (1ULL << 1)
#endif
        ruleset_attr.scoped = PICO_LL_SCOPE_ABSTRACT_UNIX_SOCKET | PICO_LL_SCOPE_SIGNAL;
        attr_sz = sizeof(ruleset_attr);
    }

    int ruleset_fd = (int)syscall(SYS_landlock_create_ruleset, &ruleset_attr, attr_sz, 0);
    if (ruleset_fd < 0 && attr_sz > sizeof(uint64_t) * 2) {
        ruleset_attr.scoped = 0;
        attr_sz = sizeof(uint64_t) * 2;
        if (ruleset_attr.handled_access_net == 0) {
            attr_sz = sizeof(uint64_t);
        }
        ruleset_fd = (int)syscall(SYS_landlock_create_ruleset, &ruleset_attr, attr_sz, 0);
    }
    if (ruleset_fd < 0 && attr_sz > sizeof(uint64_t)) {
        ruleset_attr.handled_access_net = 0;
        ruleset_fd = (int)syscall(SYS_landlock_create_ruleset, &ruleset_attr, sizeof(uint64_t), 0);
    }
    if (ruleset_fd < 0 && (ruleset_attr.handled_access_fs & PICO_LL_FS_IOCTL_DEV) != 0) {
        ruleset_attr.handled_access_fs &= ~PICO_LL_FS_IOCTL_DEV;
        fs_write &= ~PICO_LL_FS_IOCTL_DEV;
        pty_dev_rw &= ~PICO_LL_FS_IOCTL_DEV;
        pty_dir_rw &= ~PICO_LL_FS_IOCTL_DEV;
        ruleset_fd = (int)syscall(SYS_landlock_create_ruleset, &ruleset_attr, sizeof(uint64_t), 0);
    }
    if (ruleset_fd < 0) {
        return false;
    }

    uint64_t pty_file_mask = file_mask | (pty_dev_rw & PICO_LL_FS_IOCTL_DEV);
    landlock_add_path(ruleset_fd, "/", fs_read, file_mask);
    landlock_add_path(ruleset_fd, "/dev/null", fs_file_rw, file_mask);
    if (allow_pty) {
        landlock_add_path(ruleset_fd, "/dev/tty", pty_dev_rw, pty_file_mask);
        landlock_add_path(ruleset_fd, "/dev/ptmx", pty_dev_rw, pty_file_mask);
        landlock_add_path(ruleset_fd, "/dev/pts", pty_dir_rw, pty_file_mask);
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

    (void)prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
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
        "DATABASE_URL",
        "REDIS_URL",
        "MONGO_URI",
        "MONGODB_URI",
        "AMQP_URL",
        "WEBHOOK",
        "PGPASSFILE",
        "NETRC",
        "KUBECONFIG",
        "DOCKER_CONFIG",
        "LD_PRELOAD",
        "LD_AUDIT",
        "GPG_AGENT_INFO",
        "SSH_AGENT_PID",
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
