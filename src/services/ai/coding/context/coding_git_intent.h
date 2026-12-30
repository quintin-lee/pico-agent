#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Heuristic strength of a shell command's git state mutation.
 *
 * Ordered by strength: broader/remote mutations dominate narrower local ones
 * when a command chains multiple git invocations (for example
 * `git add -A && git commit && git push` yields REMOTE).
 */
typedef enum {
    CODING_GIT_INTENT_NONE = 0,
    CODING_GIT_INTENT_WORKTREE_OR_INDEX = 1,
    CODING_GIT_INTENT_REFS = 2,
    CODING_GIT_INTENT_REMOTE = 3
} coding_git_intent_t;

/**
 * @brief Classify a shell command string by the strongest git mutation it
 *        appears to perform. Quote-aware segment splitting and loose `git`
 *        token detection handle wrappers (sudo/env/nice), absolute paths,
 *        global options and chained commands. Read-only git commands and
 *        non-git commands return CODING_GIT_INTENT_NONE.
 */
coding_git_intent_t coding_git_intent_classify(const char* command);

/**
 * @brief Whether the intent warrants refreshing remote refs (fetch).
 */
bool coding_git_intent_needs_fetch(coding_git_intent_t intent);

/** @brief Stable lowercase name ("none", "worktree", "refs", "remote"). */
const char* coding_git_intent_name(coding_git_intent_t intent);

/** @brief Maximum command/id copied into the pending shell mutation record. */
#define CODING_GIT_INTENT_CALL_ID_CAP 96
#define CODING_GIT_INTENT_COMMAND_CAP 1024

/**
 * @brief Pending shell mutation associated with an in-flight tool call.
 */
typedef struct {
    char                call_id[CODING_GIT_INTENT_CALL_ID_CAP];
    char                command[CODING_GIT_INTENT_COMMAND_CAP];
    coding_git_intent_t intent;
} coding_git_intent_pending_t;

/**
 * @brief Inspect a shell tool call and snapshot its mutation intent.
 *        Incremental shell tools (shell_start/poll/stop, write_stdin) do not
 *        carry a fresh command and return false; non-shell tools, missing
 *        commands, and invalid arguments return false. When the command is
 *        valid but read-only, returns true with NONE so the call slot can be
 *        decisively cleared.
 */
bool coding_git_intent_shell_call(const char*                  call_id,
                                  const char*                  tool_name,
                                  const char*                  args_json,
                                  coding_git_intent_pending_t* out);

/** @brief Whether a tool result can indicate completion of a shell mutation. */
bool coding_git_intent_shell_result_related(const char* tool_name);

/** @brief Parse result JSON; true only when running is explicitly true. */
bool coding_git_intent_result_running(const char* result_json);

#ifdef __cplusplus
}
#endif
