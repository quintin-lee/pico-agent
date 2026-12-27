#pragma once
#include "services/ai/policy/path_gate.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Internal helpers shared between path_gate.c and path_gate_bash.c. */

/** True if canon_path is canon_base itself or lies strictly beneath it. */
bool pg_path_under(const char* canon_path, const char* canon_base);

/** True when the path/basename matches a sensitive/secret pattern. */
bool pg_is_sensitive_path(const char* path);

/**
 * Path-independent basename predicate (single source of truth shared by
 * pg_is_sensitive_path and the search/find post-filter). Use this on search
 * hit paths, which may be workspace-relative and lack credential-dir context.
 */
bool pg_is_sensitive_basename(const char* base);

/**
 * Canonicalize a path that may not exist: realpath the longest existing prefix,
 * then append the remaining tail lexically. Returns false if nothing resolves.
 */
bool pg_canonicalize(const char* path, char* out, size_t out_sz);

/**
 * Bash workspace gate: scan a shell command for `rm` targets that are outside
 * the workspace or cannot be resolved safely. Sets *res and returns true when
 * a gate fires (forces confirmation).
 */
bool pg_gate_bash(const char* ws_canon, const char* cmd, ai_path_gate_result_t* res);

#ifdef __cplusplus
}
#endif
