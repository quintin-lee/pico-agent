#pragma once

#include "services/ai/coding/context/coding_types.h"
#include <limits.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Discover hierarchical instruction files (global PICO_AGENT_HOME, then
 *        git root down to workspace_root, preferring AGENTS.override.md > AGENTS.md > CLAUDE.md).
 */
size_t coding_discover_instruction_files(const char* workspace_root,
                                         char        out_paths[][PATH_MAX],
                                         size_t      max_paths);

/**
 * @brief Set optional personality ("pragmatic"|"friendly"|"terse"), developer instructions,
 *        and model_instructions_file path injected into workspace system prompts.
 */
void coding_context_set_overrides(const char* personality,
                                  const char* developer_instructions,
                                  const char* model_instructions_file);

/**
 * @brief Configure instruction document budget and fallback filenames
 *        (Codex `project_doc_max_bytes` / `project_doc_fallback_filenames`).
 */
void coding_context_set_doc_config(size_t max_bytes,
                                   const char (*fallbacks)[64],
                                   size_t fallback_count);

/**
 * @brief Set optional verbosity level ("low" | "medium" | "high" | "" to clear).
 */
void coding_context_set_verbosity(const char* verbosity);
void coding_context_get_verbosity(char* out, size_t cap);
void coding_context_set_model_wire_opts(const char* service_tier,
                                        const char* reasoning_summary);
void coding_context_get_model_wire_opts(char*  out_service_tier,
                                        size_t tier_cap,
                                        char*  out_reasoning_summary,
                                        size_t sum_cap);

/**
 * @brief Set or query true Plan collaboration mode (read-only + <proposed_plan> prompt).
 */
void coding_context_set_plan_mode(bool enabled);
bool coding_context_get_plan_mode(void);
const char* coding_context_plan_mode_prompt(void);

/**
 * @brief Copy active personality label into out.
 */
void coding_context_get_personality(char* out, size_t cap);

/**
 * @brief Configure local cross-session memories prompt injection.
 */
void coding_context_set_memories_config(bool enabled, int max_bytes);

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
