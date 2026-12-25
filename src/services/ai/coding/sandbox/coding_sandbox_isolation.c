#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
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
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0);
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
    /* Note: Linux Landlock LANDLOCK_RULE_PATH_BENEATH rules are strictly additive allowlists
     * (permissions along ancestor directories are OR'd; there are no negative/deny rules).
     * Once workspace_root is granted write access, adding a read-only rule on .git or
     * .pico-agent/.codex/.agents would be a no-op. Subpath RO protection therefore relies on
     * bwrap (--ro-bind) for shell commands and coding_resolve_path_ex for built-in file tools. */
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
