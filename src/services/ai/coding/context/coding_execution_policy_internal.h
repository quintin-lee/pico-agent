#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char** items;
    int    len;
    int    cap;
} coding_exec_words_t;

typedef struct {
    coding_exec_words_t** items;
    int                   len;
    int                   cap;
} coding_exec_segments_t;

/** Tokenize a shell command into simple-command segments. */
bool coding_exec_policy_lex_segments(const char* cmd, coding_exec_segments_t* segs);

/** Free segments returned by coding_exec_policy_lex_segments. */
void coding_exec_policy_segments_free(coding_exec_segments_t* segs);

/** Classify one already-tokenized invocation (no shell operators/quotes). */
unsigned coding_exec_policy_classify_argv(const char* const* argv, int argc);

/** Parse a full shell command string and test it against the policy. */
bool coding_exec_policy_shell_blocked(unsigned policy, const char* command);

#ifdef __cplusplus
}
#endif
