#pragma once

#include "csilk/csilk.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize local AI runtime (curl, ai_config from disk, tool registry, admin role).
 *        Does NOT require JWT_SECRET or SQLite.
 */
int pico_local_runtime_init(const char* explicit_config_path, char* err_buf, size_t err_cap);

/**
 * @brief Shutdown local AI runtime resources.
 */
void pico_local_runtime_shutdown(void);

/**
 * @brief Headless single-shot coding agent execution: `pico-agent exec [options] <prompt>`
 */
int pico_cli_run_exec(int argc, char** argv);

/**
 * @brief Interactive terminal coding REPL: `pico-agent cli [options]`
 */
int pico_cli_run_interactive(int argc, char** argv);

/**
 * @brief Resume an existing coding session: `pico-agent resume [--last|<id>] [options]`
 */
int pico_cli_run_resume(int argc, char** argv);

/**
 * @brief Fork an existing coding session: `pico-agent fork [--last|<id>] [options]`
 */
int pico_cli_run_fork(int argc, char** argv);

/**
 * @brief Manage persisted CLI/TUI sessions: `pico-agent sessions [list|show|rename|delete|export]`
 */
int pico_cli_run_sessions(int argc, char** argv);

/**
 * @brief Run a read-only code review: `pico-agent review [--base <ref>|--uncommitted|--commit <sha>]`
 */
int pico_cli_run_review(int argc, char** argv);

/**
 * @brief Manage local MCP servers: `pico-agent mcp [list|add|remove|test]`
 */
int pico_cli_run_mcp(int argc, char** argv);

/**
 * @brief Run a command directly inside the configured sandbox.
 */
int pico_cli_run_sandbox(int argc, char** argv);

/**
 * @brief Inspect and update layered coding config.
 */
int pico_cli_run_config(int argc, char** argv);

/**
 * @brief Generate shell completion scripts (bash|zsh|fish).
 */
int pico_cli_run_completion(int argc, char** argv);

/**
 * @brief Apply a unified or Codex multi-file patch directly without invoking an LLM.
 */
int pico_cli_run_apply(int argc, char** argv);

/**
 * @brief Evaluate shell commands against exec_policy rules.
 */
int pico_cli_run_execpolicy(int argc, char** argv);

/**
 * @brief List installed plugins that ship hooks and manage hook trust: `pico-agent plugin [list|trust|untrust]`.
 */
int pico_cli_run_plugin(int argc, char** argv);

/**
 * @brief Manage local API credentials (~/.pico-agent/auth.json).
 */
int pico_cli_run_login(int argc, char** argv);
int pico_cli_run_logout(int argc, char** argv);
int pico_cli_run_auth(int argc, char** argv);

/**
 * @brief Inspect and toggle coding feature flags.
 */
int pico_cli_run_features(int argc, char** argv);

/**
 * @brief Run environment, sandbox, provider, and workspace diagnostics.
 */
int pico_cli_run_doctor(int argc, char** argv);

/**
 * @brief Inspect and scaffold built-in/custom subagent definitions.
 */
int pico_cli_run_agents(int argc, char** argv);

/**
 * @brief Manage persistent git worktrees (list/create/diff/apply/merge/remove/clean).
 */
int pico_cli_run_worktree(int argc, char** argv);

/**
 * @brief Manage local cross-session coding memories (list/add/forget/clear).
 */
int pico_cli_run_memories(int argc, char** argv);

/**
 * @brief Validate text (optionally wrapped in markdown code fences) against a JSON Schema subset.
 */
bool pico_cli_validate_json_schema(const char*         text,
                                   const csilk_json_t* schema,
                                   char*               err_buf,
                                   size_t              err_cap);

#ifdef __cplusplus
}
#endif
