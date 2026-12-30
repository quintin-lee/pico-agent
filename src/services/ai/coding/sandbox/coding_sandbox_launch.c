#include "services/ai/coding/sandbox/coding_sandbox_priv.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static void
sb_set_err(char* buf, size_t cap, const char* msg)
{
    if (buf && cap > 0) {
        snprintf(buf, cap, "%s", msg ? msg : "sandbox error");
    }
}

static bool
is_within_writable(const coding_sandbox_launch_plan_t* plan, const char* path)
{
    if (!plan || !path || !path[0]) {
        return false;
    }
    if (coding_path_is_within(plan->root_real, path)) {
        return true;
    }
    for (size_t i = 0; i < plan->extra_n; i++) {
        if (coding_path_is_within(plan->extra_real[i], path)) {
            return true;
        }
    }
    return false;
}

static void
push_unique_path(char arr[][PATH_MAX], size_t* count, size_t max_items, const char* path)
{
    if (!path || !path[0] || *count >= max_items) {
        return;
    }
    if (strlen(path) >= PATH_MAX) {
        return;
    }
    for (size_t i = 0; i < *count; i++) {
        if (strcmp(arr[i], path) == 0) {
            return;
        }
    }
    snprintf(arr[(*count)++], PATH_MAX, "%s", path);
}

static void
maybe_add_ro(coding_sandbox_launch_plan_t* plan, const char* path, bool want_dir)
{
    struct stat st;
    if (!path || !path[0] || stat(path, &st) != 0) {
        return;
    }
    if (want_dir ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) {
        return;
    }
    push_unique_path(plan->ro_paths, &plan->ro_count, 64, path);
}

static void
collect_protected_ro_for_dir(coding_sandbox_launch_plan_t* plan, const char* dir_real)
{
    if (!dir_real || !dir_real[0]) {
        return;
    }
    char cand[PATH_MAX + 32];
    if (snprintf(cand, sizeof(cand), "%s/.git", dir_real) < (int)sizeof(cand)) {
        maybe_add_ro(plan, cand, false);
    }

    char git_dir[PATH_MAX];
    char common_dir[PATH_MAX];
    if (coding_sandbox_resolve_git_dir_for_root(
            dir_real, git_dir, sizeof(git_dir), common_dir, sizeof(common_dir))) {
        if (snprintf(cand, sizeof(cand), "%s/hooks", git_dir) < (int)sizeof(cand)) {
            maybe_add_ro(plan, cand, true);
        }
        if (snprintf(cand, sizeof(cand), "%s/config", git_dir) < (int)sizeof(cand)) {
            maybe_add_ro(plan, cand, false);
        }
        if (snprintf(cand, sizeof(cand), "%s/HEAD", git_dir) < (int)sizeof(cand)) {
            maybe_add_ro(plan, cand, false);
        }
        if (snprintf(cand, sizeof(cand), "%s/objects", git_dir) < (int)sizeof(cand)) {
            maybe_add_ro(plan, cand, true);
        }
        if (snprintf(cand, sizeof(cand), "%s/info", git_dir) < (int)sizeof(cand)) {
            maybe_add_ro(plan, cand, true);
        }
        if (snprintf(cand, sizeof(cand), "%s/modules", git_dir) < (int)sizeof(cand)) {
            maybe_add_ro(plan, cand, true);
        }
        if (snprintf(cand, sizeof(cand), "%s/worktrees", git_dir) < (int)sizeof(cand)) {
            maybe_add_ro(plan, cand, true);
        }
        if (common_dir[0]) {
            if (snprintf(cand, sizeof(cand), "%s/hooks", common_dir) < (int)sizeof(cand)) {
                maybe_add_ro(plan, cand, true);
            }
            if (snprintf(cand, sizeof(cand), "%s/config", common_dir) < (int)sizeof(cand)) {
                maybe_add_ro(plan, cand, false);
            }
            if (snprintf(cand, sizeof(cand), "%s/objects", common_dir) < (int)sizeof(cand)) {
                maybe_add_ro(plan, cand, true);
            }
            if (snprintf(cand, sizeof(cand), "%s/info", common_dir) < (int)sizeof(cand)) {
                maybe_add_ro(plan, cand, true);
            }
            if (snprintf(cand, sizeof(cand), "%s/modules", common_dir) < (int)sizeof(cand)) {
                maybe_add_ro(plan, cand, true);
            }
            if (snprintf(cand, sizeof(cand), "%s/worktrees", common_dir) < (int)sizeof(cand)) {
                maybe_add_ro(plan, cand, true);
            }
        }
    }

    static const char* const k_agent_dirs[] = {".pico-agent", ".codex", ".agents"};
    for (size_t i = 0; i < sizeof(k_agent_dirs) / sizeof(k_agent_dirs[0]); i++) {
        if (snprintf(cand, sizeof(cand), "%s/%s", dir_real, k_agent_dirs[i]) < (int)sizeof(cand)) {
            maybe_add_ro(plan, cand, true);
        }
    }
}

static void
maybe_add_mask(const coding_sandbox_launch_plan_t* plan,
               char                                arr[][PATH_MAX],
               size_t*                             count,
               size_t                              max_items,
               const char*                         raw_path,
               bool                                want_dir)
{
    if (!raw_path || !raw_path[0] || *count >= max_items) {
        return;
    }
    struct stat st;
    if (stat(raw_path, &st) != 0) {
        return;
    }
    if (want_dir ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) {
        return;
    }
    char real_buf[PATH_MAX];
    const char* canon = realpath(raw_path, real_buf) ? real_buf : raw_path;
    if (is_within_writable(plan, canon)) {
        return;
    }
    push_unique_path(arr, count, max_items, canon);
    if (strcmp(raw_path, canon) != 0 && !is_within_writable(plan, raw_path)) {
        push_unique_path(arr, count, max_items, raw_path);
    }
}

static void
collect_credential_masks(coding_sandbox_launch_plan_t* plan)
{
    char cand[PATH_MAX + 64];
    const char* home = getenv("HOME");
    if (home && home[0]) {
        static const char* const k_mask_dirs[] = {
            ".ssh", ".gnupg", ".aws", ".kube", ".docker",
        };
        for (size_t i = 0; i < sizeof(k_mask_dirs) / sizeof(k_mask_dirs[0]); i++) {
            if (snprintf(cand, sizeof(cand), "%s/%s", home, k_mask_dirs[i]) < (int)sizeof(cand)) {
                maybe_add_mask(plan,
                               plan->mask_dirs,
                               &plan->mask_dir_count,
                               CODING_SANDBOX_MAX_MASK_DIRS,
                               cand,
                               true);
            }
        }
        static const char* const k_mask_files[] = {
            ".pico-agent/auth.json",
            ".codex/auth.json",
            ".netrc",
            ".git-credentials",
            ".npmrc",
            ".pypirc",
            ".pgpass",
        };
        for (size_t i = 0; i < sizeof(k_mask_files) / sizeof(k_mask_files[0]); i++) {
            if (snprintf(cand, sizeof(cand), "%s/%s", home, k_mask_files[i]) < (int)sizeof(cand)) {
                maybe_add_mask(plan,
                               plan->mask_files,
                               &plan->mask_file_count,
                               CODING_SANDBOX_MAX_MASK_FILES,
                               cand,
                               false);
            }
        }
    }

    const char* pico_home = getenv("PICO_AGENT_HOME");
    if (pico_home && pico_home[0]) {
        if (snprintf(cand, sizeof(cand), "%s/auth.json", pico_home) < (int)sizeof(cand)) {
            maybe_add_mask(plan,
                           plan->mask_files,
                           &plan->mask_file_count,
                           CODING_SANDBOX_MAX_MASK_FILES,
                           cand,
                           false);
        }
    }
}

const char*
coding_sandbox_effective_backend_name(ai_sandbox_mode_t sandbox_mode)
{
    if (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS) {
        return "danger-full-access";
    }
    const char* forced_backend = getenv("PICO_AGENT_SANDBOX_BACKEND");
    if (forced_backend && strcasecmp(forced_backend, "landlock") == 0) {
        return coding_landlock_available() ? "landlock" : "direct";
    }
    if (forced_backend && strcasecmp(forced_backend, "direct") == 0) {
        return "direct";
    }
    if (coding_bwrap_available()) {
        return coding_bwrap_cap_drop_available() ? "bwrap" : "bwrap-nocaps";
    }
    if (coding_landlock_available()) {
        return "landlock";
    }
    return "direct";
}

int
coding_sandbox_plan_prepare(const char*                   workspace_root,
                            const char* const*            extra_writable_dirs,
                            size_t                        extra_writable_dir_count,
                            const char*                   cwd,
                            ai_sandbox_mode_t             sandbox_mode,
                            bool                          allow_network,
                            coding_sandbox_launch_plan_t* out_plan,
                            char*                         err_buf,
                            size_t                        err_cap)
{
    if (!out_plan) {
        sb_set_err(err_buf, err_cap, "invalid sandbox plan");
        return -1;
    }
    memset(out_plan, 0, sizeof(*out_plan));
    out_plan->sandbox_mode = sandbox_mode;
    out_plan->allow_network = allow_network;

    const char* raw_root = (workspace_root && workspace_root[0]) ? workspace_root : ".";
    if (!realpath(raw_root, out_plan->root_real)) {
        sb_set_err(err_buf, err_cap, "invalid workspace_root");
        return -1;
    }

    out_plan->extra_n = coding_sandbox_canonicalize_extra_dirs(
        extra_writable_dirs, extra_writable_dir_count, out_plan->extra_real);

    if (cwd && cwd[0]) {
        bool allow_outside = (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
        if (coding_resolve_path_ex(out_plan->root_real,
                                   extra_writable_dirs,
                                   extra_writable_dir_count,
                                   cwd,
                                   false,
                                   allow_outside,
                                   false,
                                   out_plan->eff_cwd,
                                   sizeof(out_plan->eff_cwd),
                                   err_buf,
                                   err_cap) != 0) {
            return -1;
        }
    } else {
        snprintf(out_plan->eff_cwd, sizeof(out_plan->eff_cwd), "%s", out_plan->root_real);
    }

    const char* forced_backend = getenv("PICO_AGENT_SANDBOX_BACKEND");
    if (sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
        if (forced_backend && strcasecmp(forced_backend, "landlock") == 0) {
            out_plan->use_landlock = coding_landlock_available();
        } else if (forced_backend && strcasecmp(forced_backend, "direct") == 0) {
            out_plan->use_bwrap = false;
            out_plan->use_landlock = false;
        } else {
            out_plan->use_bwrap = coding_bwrap_available();
            out_plan->use_landlock = !out_plan->use_bwrap && coding_landlock_available();
        }
    }
    out_plan->use_unshare_pid = out_plan->use_bwrap && coding_bwrap_unshare_pid_available();
    out_plan->use_unshare_ipc = out_plan->use_bwrap && coding_bwrap_unshare_ipc_available();
    out_plan->use_cap_drop = out_plan->use_bwrap && coding_bwrap_cap_drop_available();

    if (sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS && !out_plan->use_bwrap &&
        !out_plan->use_landlock) {
        const char* strict_sb = getenv("PICO_AGENT_SANDBOX_STRICT");
        const char* allow_unsb = getenv("PICO_AGENT_SANDBOX_ALLOW_UNSANDBOXED");
        bool        allow_direct =
            !(strict_sb && strcmp(strict_sb, "1") == 0) &&
            ((strict_sb && strcmp(strict_sb, "0") == 0) ||
             (allow_unsb && strcmp(allow_unsb, "1") == 0));
        if (!allow_direct) {
            snprintf(out_plan->backend_name, sizeof(out_plan->backend_name), "unavailable");
            sb_set_err(err_buf,
                       err_cap,
                       "sandbox backend unavailable (no bwrap/landlock; set PICO_AGENT_SANDBOX_ALLOW_UNSANDBOXED=1 or danger-full-access to override)");
            return -1;
        }
    }

    if (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS) {
        snprintf(out_plan->backend_name, sizeof(out_plan->backend_name), "danger-full-access");
    } else if (out_plan->use_bwrap) {
        snprintf(out_plan->backend_name,
                 sizeof(out_plan->backend_name),
                 "%s",
                 out_plan->use_cap_drop ? "bwrap" : "bwrap-nocaps");
    } else if (out_plan->use_landlock) {
        snprintf(out_plan->backend_name, sizeof(out_plan->backend_name), "landlock");
    } else {
        snprintf(out_plan->backend_name, sizeof(out_plan->backend_name), "direct");
    }

    if (sandbox_mode == AI_SANDBOX_WORKSPACE_WRITE) {
        collect_protected_ro_for_dir(out_plan, out_plan->root_real);
        for (size_t i = 0; i < out_plan->extra_n; i++) {
            collect_protected_ro_for_dir(out_plan, out_plan->extra_real[i]);
        }
    }

    if (sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
        collect_credential_masks(out_plan);
    }

    return 0;
}

static bool
argv_push(const char** argv, size_t cap, size_t* idx, const char* s)
{
    if (*idx + 2 > cap) {
        return false;
    }
    argv[(*idx)++] = s;
    return true;
}

static bool
argv_push2(const char** argv, size_t cap, size_t* idx, const char* a, const char* b)
{
    if (*idx + 3 > cap) {
        return false;
    }
    argv[(*idx)++] = a;
    argv[(*idx)++] = b;
    return true;
}

static bool
argv_push3(const char** argv, size_t cap, size_t* idx, const char* a, const char* b, const char* c)
{
    if (*idx + 4 > cap) {
        return false;
    }
    argv[(*idx)++] = a;
    argv[(*idx)++] = b;
    argv[(*idx)++] = c;
    return true;
}

/* Fail-closed argv construction: every push (including the credential masks,
 * protected ro-binds and the trailing chdir/"--") must fit; returning argc==0
 * signals "argv incomplete" so callers can NEVER exec a weakened sandbox
 * silently. On failure argv[] is left unterminated and callers must not use. */
static size_t
append_bwrap_common_prefix(const coding_sandbox_launch_plan_t* plan,
                           bool                                die_with_parent,
                           bool                                add_xdg_cache,
                           const char**                        argv,
                           size_t                              argv_cap)
{
    size_t idx = 0;
    if (!argv_push(argv, argv_cap, &idx, "bwrap")) return 0;
    if (die_with_parent && !argv_push(argv, argv_cap, &idx, "--die-with-parent")) return 0;
    if (plan->use_unshare_pid || die_with_parent) {
        if (!argv_push(argv, argv_cap, &idx, "--new-session")) return 0;
    }
    if (!argv_push3(argv, argv_cap, &idx, "--ro-bind", "/", "/")) return 0;
    if (!argv_push2(argv, argv_cap, &idx, "--dev", "/dev")) return 0;
    if (!argv_push2(argv, argv_cap, &idx, "--proc", "/proc")) return 0;
    if (!argv_push2(argv, argv_cap, &idx, "--tmpfs", "/tmp")) return 0;
    if (plan->use_unshare_pid && !argv_push(argv, argv_cap, &idx, "--unshare-pid")) return 0;
    if (plan->use_unshare_ipc && !argv_push(argv, argv_cap, &idx, "--unshare-ipc")) return 0;
    if (plan->use_cap_drop && !argv_push2(argv, argv_cap, &idx, "--cap-drop", "ALL")) return 0;
    if (!plan->allow_network && !argv_push(argv, argv_cap, &idx, "--unshare-net")) return 0;
    if (!argv_push3(argv, argv_cap, &idx, "--setenv", "TMPDIR", "/tmp")) return 0;
    if (add_xdg_cache) {
        if (!argv_push3(argv, argv_cap, &idx, "--setenv", "XDG_CACHE_HOME", "/tmp/pico-lsp-cache")) {
            return 0;
        }
    }
    for (size_t i = 0; i < plan->mask_dir_count; i++) {
        if (!argv_push2(argv, argv_cap, &idx, "--tmpfs", plan->mask_dirs[i])) return 0;
    }
    for (size_t i = 0; i < plan->mask_file_count; i++) {
        if (!argv_push3(argv, argv_cap, &idx, "--ro-bind", "/dev/null", plan->mask_files[i])) {
            return 0;
        }
    }
    if (plan->sandbox_mode == AI_SANDBOX_WORKSPACE_WRITE) {
        if (!argv_push3(argv, argv_cap, &idx, "--bind", plan->root_real, plan->root_real)) {
            return 0;
        }
        for (size_t i = 0; i < plan->extra_n; i++) {
            if (!argv_push3(argv, argv_cap, &idx, "--bind", plan->extra_real[i], plan->extra_real[i])) {
                return 0;
            }
        }
        for (size_t i = 0; i < plan->ro_count; i++) {
            if (!argv_push3(argv, argv_cap, &idx, "--ro-bind", plan->ro_paths[i], plan->ro_paths[i])) {
                return 0;
            }
        }
    } else {
        if (strncmp(plan->root_real, "/tmp/", 5) == 0 || strcmp(plan->root_real, "/tmp") == 0) {
            if (!argv_push3(argv, argv_cap, &idx, "--ro-bind", plan->root_real, plan->root_real)) {
                return 0;
            }
        }
        for (size_t i = 0; i < plan->extra_n; i++) {
            if (strncmp(plan->extra_real[i], "/tmp/", 5) == 0 ||
                strcmp(plan->extra_real[i], "/tmp") == 0) {
                if (!argv_push3(argv, argv_cap, &idx, "--ro-bind", plan->extra_real[i], plan->extra_real[i])) {
                    return 0;
                }
            }
        }
    }
    if (!argv_push2(argv, argv_cap, &idx, "--chdir", plan->eff_cwd)) return 0;
    if (!argv_push(argv, argv_cap, &idx, "--")) return 0;
    return idx;
}

size_t
coding_sandbox_build_bwrap_argv(const coding_sandbox_launch_plan_t* plan,
                                bool                                die_with_parent,
                                const char*                         shell_path,
                                const char*                         shell_flag,
                                const char*                         command,
                                const char**                        argv,
                                size_t                              argv_cap)
{
    if (!plan || !argv || argv_cap < 32) return 0;
    size_t idx = append_bwrap_common_prefix(plan, die_with_parent, false, argv, argv_cap);
    if (idx == 0) return 0;
    if (!argv_push(argv, argv_cap, &idx, (shell_path && shell_path[0]) ? shell_path : "/bin/sh")) {
        return 0;
    }
    if (!argv_push(argv, argv_cap, &idx, (shell_flag && shell_flag[0]) ? shell_flag : "-c")) {
        return 0;
    }
    if (!argv_push(argv, argv_cap, &idx, command ? command : "")) return 0;
    argv[idx] = NULL;
    return idx;
}

size_t
coding_sandbox_build_bwrap_exec_argv(const coding_sandbox_launch_plan_t* plan,
                                     bool                                die_with_parent,
                                     const char* const*                  cmd_argv,
                                     size_t                              cmd_argc,
                                     const char**                        argv,
                                     size_t                              argv_cap)
{
    if (!plan || !cmd_argv || cmd_argc == 0 || !argv || argv_cap < 32) return 0;
    size_t idx = append_bwrap_common_prefix(plan, die_with_parent, true, argv, argv_cap);
    if (idx == 0) return 0;
    for (size_t i = 0; i < cmd_argc; i++) {
        if (!argv_push(argv, argv_cap, &idx, cmd_argv[i])) return 0;
    }
    argv[idx] = NULL;
    return idx;
}
