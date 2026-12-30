#pragma once

#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_types.h"
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int   exit_code;
    bool  timed_out;
    bool  cancelled;
    bool  truncated;
    char  sandbox_backend[32];
    char  log_path[256];
    char* stdout_buf;
    char* stderr_buf;
} coding_shell_result_t;

void coding_shell_result_free(coding_shell_result_t* res);

/**
 * @brief Resolve and validate a file path relative to workspace_root.
 *        Prevents path traversal outside workspace and blocks writes to protected .git metadata
 *        unless allow_outside_read/danger mode is explicitly permitted by caller.
 */
int coding_resolve_path_ex(const char*        workspace_root,
                           const char* const* extra_writable_dirs,
                           size_t             extra_writable_dir_count,
                           const char*        input_path,
                           bool               for_write,
                           bool               allow_outside_read,
                           bool               allow_protected_git_write,
                           char*              out_path,
                           size_t             out_cap,
                           char*              err_buf,
                           size_t             err_cap);

int coding_resolve_path(const char* workspace_root,
                        const char* input_path,
                        bool        for_write,
                        bool        allow_outside_read,
                        bool        allow_protected_git_write,
                        char*       out_path,
                        size_t      out_cap,
                        char*       err_buf,
                        size_t      err_cap);

/**
 * @brief Returns true if bubblewrap (bwrap) works in the current environment.
 */
bool coding_bwrap_available(void);

/**
 * @brief Returns true if bubblewrap supports --cap-drop ALL in the current environment.
 */
bool coding_bwrap_cap_drop_available(void);

/**
 * @brief Returns true if bubblewrap supports --unshare-ipc in the current environment.
 */
bool coding_bwrap_unshare_ipc_available(void);

/**
 * @brief Apply non-filesystem child process hardening (RLIMIT_CORE=0, PR_SET_DUMPABLE=0).
 */
void coding_sandbox_apply_child_hardening(ai_sandbox_mode_t sandbox_mode);

#define CODING_SANDBOX_MAX_MASK_DIRS 16
#define CODING_SANDBOX_MAX_MASK_FILES 24
#define CODING_SANDBOX_BWRAP_ARGV_CAP 384

typedef struct {
    char              root_real[PATH_MAX];
    char              extra_real[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t            extra_n;
    char              eff_cwd[PATH_MAX];
    char              ro_paths[64][PATH_MAX];
    size_t            ro_count;
    char              mask_dirs[CODING_SANDBOX_MAX_MASK_DIRS][PATH_MAX];
    size_t            mask_dir_count;
    char              mask_files[CODING_SANDBOX_MAX_MASK_FILES][PATH_MAX];
    size_t            mask_file_count;
    ai_sandbox_mode_t sandbox_mode;
    bool              allow_network;
    bool              use_bwrap;
    bool              use_landlock;
    bool              use_unshare_pid;
    bool              use_unshare_ipc;
    bool              use_cap_drop;
    char              backend_name[32];
} coding_sandbox_launch_plan_t;

const char* coding_sandbox_effective_backend_name(ai_sandbox_mode_t sandbox_mode);

int coding_sandbox_plan_prepare(const char*                   workspace_root,
                                const char* const*            extra_writable_dirs,
                                size_t                        extra_writable_dir_count,
                                const char*                   cwd,
                                ai_sandbox_mode_t             sandbox_mode,
                                bool                          allow_network,
                                coding_sandbox_launch_plan_t* out_plan,
                                char*                         err_buf,
                                size_t                        err_cap);

/* Fail-closed builders: argc == 0 means the argv did not fit and callers must
 * NOT exec (a partially built argv could silently drop credential masks or
 * protected read-only binds). */
size_t coding_sandbox_build_bwrap_argv(const coding_sandbox_launch_plan_t* plan,
                                       bool                                die_with_parent,
                                       const char*                         shell_path,
                                       const char*                         shell_flag,
                                       const char*                         command,
                                       const char**                        argv,
                                       size_t                              argv_cap);

size_t coding_sandbox_build_bwrap_exec_argv(const coding_sandbox_launch_plan_t* plan,
                                            bool                                die_with_parent,
                                            const char* const*                  cmd_argv,
                                            size_t                              cmd_argc,
                                            const char**                        argv,
                                            size_t                              argv_cap);

/**
 * @brief Returns true if Linux Landlock LSM is supported by the running kernel.
 */
bool coding_landlock_available(void);

/**
 * @brief Returns the active Linux Landlock ABI version (0 if unsupported).
 */
int coding_landlock_abi_version(void);

/**
 * @brief Apply Linux Landlock filesystem (and ABI v4+ TCP network) restrictions to the calling process.
 */
bool coding_landlock_apply_ex(const char*        workspace_root,
                              const char* const* extra_writable_dirs,
                              size_t             extra_writable_dir_count,
                              ai_sandbox_mode_t  sandbox_mode,
                              bool               allow_pty,
                              bool               allow_network);

/**
 * @brief Apply Linux Landlock filesystem restrictions to the calling process.
 */
bool coding_landlock_apply(const char*        workspace_root,
                           const char* const* extra_writable_dirs,
                           size_t             extra_writable_dir_count,
                           ai_sandbox_mode_t  sandbox_mode,
                           bool               allow_pty);

/**
 * @brief Run a shell command with process-group isolation, timeout, cancel token,
 *        optional bubblewrap sandboxing, streaming output callbacks, and head/tail truncation.
 */
int coding_shell_run_ex(const char*            workspace_root,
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
                        coding_shell_result_t* out_res);

int coding_shell_run(const char*          workspace_root,
                     const char*          cwd,
                     const char*          command,
                     ai_sandbox_mode_t    sandbox_mode,
                     bool                 allow_network,
                     int                  timeout_ms,
                     const volatile bool* cancel_token,
                     ai_coding_output_cb  on_output_chunk,
                     void*                chunk_udata,
                     coding_shell_result_t* out_res);

typedef struct {
    bool                  needs_approval;
    ai_exec_rule_action_t matched_rule;
    bool                  is_safe_readonly;
    bool                  is_dangerous;
    bool                  is_chained;
    char                  prefix_key[128];
    char                  reason[256];
    char                  justification[160];
} coding_exec_policy_eval_t;

/**
 * @brief Structured evaluation of whether a coding tool call requires approval.
 */
void coding_exec_policy_evaluate(const char*                  tool_name,
                                 const csilk_json_t*          args,
                                 ai_sandbox_mode_t            sandbox_mode,
                                 ai_approval_policy_t         policy,
                                 ai_approval_session_cache_t* cache,
                                 coding_exec_policy_eval_t*   out);

/**
 * @brief Evaluate whether a coding tool call requires interactive user approval.
 * @return true if approval is required before executing.
 */
bool coding_exec_policy_needs_approval(const char*                  tool_name,
                                       const csilk_json_t*          args,
                                       ai_sandbox_mode_t            sandbox_mode,
                                       ai_approval_policy_t         policy,
                                       ai_approval_session_cache_t* cache,
                                       char*                        out_prefix_key,
                                       size_t                       key_cap,
                                       char*                        out_reason,
                                       size_t                       reason_cap);

void                  coding_exec_policy_set_rules(const ai_exec_policy_rule_t* rules,
                                                     size_t                       count);
void                  coding_exec_policy_clear_rules(void);
size_t                coding_exec_policy_get_rules(ai_exec_policy_rule_t* out, size_t max_rules);
ai_exec_rule_action_t coding_exec_policy_match_rule(const char* command);
ai_exec_rule_action_t coding_exec_policy_match_rule_ex(const char* command,
                                                       char*       out_justification,
                                                       size_t      just_cap);
bool coding_exec_policy_tool_is_forbidden(const char* tool_name, const csilk_json_t* args);
size_t                coding_exec_policy_parse_rules_text(const char*            text,
                                                          ai_exec_policy_rule_t* out_rules,
                                                          size_t                 max_rules);
size_t                coding_exec_policy_parse_rules_file(const char*            path,
                                                          ai_exec_policy_rule_t* out_rules,
                                                          size_t                 max_rules);
size_t                coding_exec_policy_load_rules_dir(const char*            dir_path,
                                                        ai_exec_policy_rule_t* out_rules,
                                                        size_t                 max_rules);
int                   coding_exec_policy_validate_rules_file(const char* path,
                                                             size_t*     out_rules,
                                                             size_t*     out_passed,
                                                             size_t*     out_failed,
                                                             char*       err_buf,
                                                             size_t      err_cap);
bool                  coding_resolve_git_dirs(const char* workspace_root,
                                              char*       out_git_dir,
                                              size_t      dir_cap,
                                              char*       out_common_dir,
                                              size_t      common_cap);

void   coding_shell_env_policy_set(const ai_shell_env_policy_t* policy);
void   coding_shell_env_policy_get(ai_shell_env_policy_t* out);
void   coding_shell_env_policy_reset(void);
void   coding_sandbox_set_default_network_access(bool allow_network);
bool   coding_sandbox_get_default_network_access(void);
bool   coding_shell_env_is_secret_key(const char* key);
char** coding_shell_build_child_env(ai_sandbox_mode_t sandbox_mode);
void   coding_shell_free_child_env(char** envp);
bool   coding_bwrap_unshare_pid_available(void);

/**
 * @brief Check whether a path is inside canonical workspace root.
 */
bool coding_path_is_within(const char* canonical_root, const char* candidate);

#ifdef __cplusplus
}
#endif
