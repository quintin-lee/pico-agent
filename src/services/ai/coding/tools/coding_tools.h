#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register all built-in coding tools (read_file, list_dir, search_files,
 *        find_files, file_outline, apply_patch, shell_exec, run_checks, etc.).
 *        All are tagged is_coding_tool=true so they are excluded from default
 *        remote HTTP chat definitions.
 */
void ai_tool_coding_register_all(void);

/**
 * @brief Returns true if tool_name is one of the built-in coding tools.
 */
bool ai_tool_coding_is_coding_tool(const char* tool_name);

/**
 * @brief Returns true if tool_name belongs to the shell execution family
 *        (shell_exec, shell_command, exec_command, shell_start).
 */
bool coding_tool_is_shell_exec_family(const char* tool_name);

/**
 * @brief Returns true if tool_name belongs to the shell stdin/poll family
 *        (shell_poll, write_stdin).
 */
bool coding_tool_is_shell_poll_family(const char* tool_name);

/**
 * @brief Returns true if tool_name is a one-shot shell execution command
 *        (shell_exec, shell_command).
 */
bool coding_tool_is_shell_oneshot_family(const char* tool_name);

#ifdef __cplusplus
}
#endif
