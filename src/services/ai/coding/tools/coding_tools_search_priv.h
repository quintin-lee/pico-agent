#pragma once

#include "services/ai/coding/tools/coding_tools_priv.h"
#include <stdbool.h>
#include <stddef.h>

typedef enum {
    SEARCH_MODE_CONTENT = 0,
    SEARCH_MODE_FILES = 1,
    SEARCH_MODE_COUNT = 2,
} coding_search_mode_t;

/* `multiline` switches the fallback from line-by-line matching to a
 * whole-file buffer match (POSIX ERE, "." matches newlines via
 * REG_NEWLINE-off semantics), mirroring rg -U for the patterns the test
 * suite and agents rely on. */
/* On truncation the fallback mirrors the rg path's spill contract: matched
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

bool coding_search_parse_rg_line(char*        line,
                                 bool         allow_context_sep,
                                 char**       out_file,
                                 int*         out_line,
                                 const char** out_text,
                                 bool*        out_is_match);

bool coding_search_parse_rg_count_line(char* line, char** out_file, int* out_count);

void coding_search_spill_write_all(int fd, const char* data, size_t len);
