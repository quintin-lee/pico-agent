#pragma once

#include "services/ai/coding/coding_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Build Codex-style workspace system prompt block (OS, git branch/status,
 *        top-level tree, AGENTS.md / CLAUDE.md auto-load, instructions).
 * @return Heap-allocated string (caller frees).
 */
char* coding_build_workspace_prompt(const char*          workspace_root,
                                    ai_sandbox_mode_t    sandbox_mode,
                                    ai_approval_policy_t approval_policy);

/**
 * @brief Build a system prompt block for a remote runner without reading server local disk.
 */
char* coding_build_remote_workspace_prompt(const char*          workspace_root,
                                           ai_sandbox_mode_t    sandbox_mode,
                                           ai_approval_policy_t approval_policy,
                                           const char*          runner_context);

/**
 * @brief Inspect git branch, short status, and unstaged/staged diff for workspace_root.
 */
int coding_get_git_diff(const char* workspace_root,
                        char**      out_branch,
                        char**      out_status,
                        char**      out_diff);

#ifdef __cplusplus
}
#endif
