#pragma once

/**
 * @file coding_tools_search_priv.h
 * @brief Shared internals of the search_files tool: rg-output line parsers,
 *        the spill writer, and the no-rg fallback walk engine.
 */

#include "services/ai/coding/tools/coding_tools_priv.h"
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

typedef enum {
    SEARCH_MODE_CONTENT = 0,
    SEARCH_MODE_FILES = 1,
    SEARCH_MODE_COUNT = 2,
} coding_search_mode_t;

/* Spill file byte cap for truncated search results (rg path and fallback). */
#define SEARCH_SPILL_MAX_BYTES (512 * 1024)

/* -------------------------------------------------------------------------- */
/* rg output parsers (coding_tools_search_parsers.c)                           */
/* -------------------------------------------------------------------------- */

bool coding_search_parse_rg_line(char*        line,
                                 bool         allow_context_sep,
                                 char**       out_file,
                                 int*         out_line,
                                 const char** out_text,
                                 bool*        out_is_match);

bool coding_search_parse_rg_count_line(char* line, char** out_file, int* out_count);

void coding_search_spill_write_all(int fd, const char* data, size_t len);

/**
 * Append one truncated-result entry to the spill file in rg --no-heading
 * format ("<file>:<line>:<text>\n"), clamped to the remaining spill budget.
 * All length arithmetic happens here so callers cannot underflow size_t when
 * the spill file is nearly full. Returns the number of bytes written.
 */
size_t coding_search_spill_append_entry(int           fd,
                                        const char*   file_label,
                                        int           line_no,
                                        const char*   text,
                                        size_t        spill_max_bytes,
                                        size_t*       spill_bytes);

/* -------------------------------------------------------------------------- */
/* rg spawn + drain (coding_tools_search_rg.c)                                */
/* -------------------------------------------------------------------------- */

/**
 * Run ripgrep with the resolved flags and drain its --no-heading output into
 * the matches array (appended to *matches_pptr). Maintains the spill file on
 * truncation (path written to spill_path). Returns true when rg ran and
 * exited normally (0/1) or was killed for spill overflow; false means rg was
 * unavailable and the caller must use the fallback walk.
 */
bool search_run_rg_and_drain(const char*        workspace_root,
                             const char* const* targets,
                             size_t             target_count,
                             const char*        pattern,
                             const char*        glob,
                             bool               case_insensitive,
                             bool               literal,
                             bool               multiline,
                             bool               sort_mtime,
                             int                search_mode,
                             int                context_lines,
                             int                offset,
                             int                max_results,
                             csilk_json_t**     matches_pptr,
                             int*               total_matches,
                             bool*              truncated,
                             char*              spill_path,
                             size_t             spill_path_cap);

/* -------------------------------------------------------------------------- */
/* Fallback walk engine (coding_tools_search_fallback.c)                      */
/* -------------------------------------------------------------------------- */

/* `multiline` switches the fallback from line-by-line matching to a
 * whole-file buffer match (POSIX ERE, "." matches newlines via
 * REG_NEWLINE-off semantics), mirroring rg -U for the patterns the test
 * suite and agents rely on.
 *
 * On truncation the fallback mirrors the rg path's spill contract: matched
 * lines beyond max_results are written to a caller-provided spill file
 * (spill_fd, capped at spill_max_bytes) and the path is reported back via
 * out_spill_path, so agents can read the full result set either way. */
void coding_search_fallback_walk(const char*   root_real,
                                 const char*   dir_path,
                                 const char*   pattern,
                                 bool          case_insensitive,
                                 bool          multiline,
                                 bool          literal,
                                 int           search_mode,
                                 int           context_lines,
                                 int           depth,
                                 int           max_results,
                                 int*          found,
                                 int*          total_matches,
                                 bool*         truncated,
                                 csilk_json_t* matches,
                                 int           spill_fd,
                                 size_t        spill_max_bytes,
                                 size_t*       spill_bytes,
                                 char*         out_spill_path,
                                 size_t        out_spill_cap);
