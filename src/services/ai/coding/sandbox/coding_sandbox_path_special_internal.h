#ifndef PICO_AGENT_CODING_SANDBOX_PATH_SPECIAL_INTERNAL_H
#define PICO_AGENT_CODING_SANDBOX_PATH_SPECIAL_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>

/* Single source of truth for special-directory expansion (`~`, `$TMPDIR`,
 * `$HOME`, `${NAME}` prefixes) shared by coding_sandbox_path.c and its
 * internal translation unit. Mirrors JeikCode's special_dirs::lookup so the
 * sandboxed shell env and the tool-side path resolution never drift. */

/** @brief Resolve a special-directory NAME (case-insensitive) to its path. */
bool coding_special_dir_lookup(const char* name, char* out, size_t cap);

/** @brief Expand a leading `~`/`$NAME`/`${NAME}` prefix of `in` into `out`. */
bool coding_expand_special_prefix(const char* in, char* out, size_t cap);

#endif /* PICO_AGENT_CODING_SANDBOX_PATH_SPECIAL_INTERNAL_H */