#pragma once

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Public discovery cap so every caller sizes its buffer from one constant;
 * coding_skills_prompt.c mirrors it privately via coding_skills_priv.h. */
#define CODING_SKILL_DISCOVER_MAX 256

typedef struct {
    char name[128];
    char description[512];
    char display_name[128];
    char short_description[256];
    char default_prompt[512];
    bool allow_implicit_invocation;
    char path[PATH_MAX];
    char source[32]; /* "workspace" or "user" */
} coding_skill_meta_t;

/**
 * @brief Discover local filesystem SKILL.md entries in precedence order:
 *        1. <workspace_root>/.agents/skills
 *        2. <workspace_root>/.pico-agent/skills
 *        3. <pico_home>/skills
 *        4. $HOME/.agents/skills
 *        First definition found for a given skill name wins. When the result
 *        fills the buffer, lower-precedence entries are dropped silently;
 *        user-facing list commands should compare the count against the
 *        buffer size to warn about truncation.
 */
size_t coding_skills_discover(const char*          workspace_root,
                              coding_skill_meta_t* out,
                              size_t               max_items);

/**
 * @brief Read SKILL.md content (up to 32KB) for a named skill.
 * @return Heap-allocated content string (caller frees), or NULL if not found.
 */
char* coding_skills_read_content(const char*          workspace_root,
                                 const char*          skill_name,
                                 coding_skill_meta_t* out_meta);

/**
 * @brief Build L1 prompt snippet listing available local skills for system prompt.
 * @return Heap-allocated string (caller frees), or NULL if no local skills exist.
 */
char* coding_skills_build_l1_prompt(const char* workspace_root);

/**
 * @brief Expand `$skill-name` mentions in a prompt by appending invoked SKILL.md bodies.
 * @return Heap-allocated expanded prompt (caller frees).
 */
char* coding_skills_expand_dollar_mentions(const char* workspace_root,
                                           const char* prompt,
                                           char*       out_attached,
                                           size_t      attached_cap);

#ifdef __cplusplus
}
#endif
