#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Apply the `user-wrap.md` template to a real user prompt (JeikCode
 *        UserWrapHook port).
 *
 * Resolution precedence (first existing file wins):
 *   1. <workspace_root>/user-wrap.md
 *   2. $PICO_AGENT_HOME/user-wrap.md (fallback: ~/.pico-agent/user-wrap.md)
 *
 * The template may contain the `{{input}}` placeholder, which is replaced by
 * the raw prompt; templates WITHOUT the placeholder are ignored (the input is
 * returned verbatim) so a stray file can never swallow the user's question.
 *
 * Hot reload: the resolved file's mtime+size are cached; an edit on disk is
 * picked up on the next call without restart.
 *
 * Scope: applied ONLY to real user prompts on the local CLI/TUI paths — never
 * to system messages, runtime notices, tool outputs or steer messages, so
 * prompt prefix caching and role semantics stay intact.
 *
 * @return Heap string (caller frees): the wrapped prompt, or a copy of `input`
 *         when no template is active. NULL only on allocation failure.
 */
char* coding_user_wrap_apply(const char* workspace_root, const char* input);

/**
 * @brief Test seam: reset the cached template (mtime/size/path) state.
 */
void coding_user_wrap_cache_reset(void);

#ifdef __cplusplus
}
#endif