#pragma once

#include <limits.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char name[128];
    char description[512];
    char argument_hint[256];
    char path[PATH_MAX];
    char source[32]; /* "workspace" or "user" */
} coding_prompt_meta_t;

/**
 * @brief Discover custom prompt templates in precedence order:
 *        1. <workspace_root>/.pico-agent/prompts/ (*.md)
 *        2. <pico_home>/prompts/ (*.md)
 *        Workspace definitions override user definitions of the same basename.
 */
size_t coding_prompts_discover(const char*           workspace_root,
                               coding_prompt_meta_t* out,
                               size_t                max_items);

/**
 * @brief Expand a `/prompts:<name> [args...]` line using the discovered template.
 *        Supports `$1`..`$9`, `$ARGUMENTS`, and named `KEY=VALUE` -> `$KEY`.
 * @return Heap-allocated expanded prompt (caller frees), or NULL if input does not
 *         start with `/prompts:` or if template lookup failed (err_buf populated on error).
 */
char* coding_prompts_expand(const char* workspace_root,
                            const char* input_line,
                            char*       out_name,
                            size_t      name_cap,
                            char*       err_buf,
                            size_t      err_cap);

#ifdef __cplusplus
}
#endif
