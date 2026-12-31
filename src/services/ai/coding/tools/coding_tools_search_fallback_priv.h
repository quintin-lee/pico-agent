#pragma once

/**
 * @file coding_tools_search_fallback_priv.h
 * @brief Internal API between coding_tools_search_fallback.c (directory walk)
 *        and coding_tools_search_fallback_file.c (per-file match engine),
 *        split from the original translation unit for file size.
 */
#include "services/ai/coding/tools/coding_tools_search_priv.h"

void search_fallback_search_file(const char*   root_real,
                                 const char*   full,
                                 const char*   pattern,
                                 bool          case_insensitive,
                                 bool          multiline,
                                 bool          literal,
                                 int           search_mode,
                                 int           context_lines,
                                 int           max_results,
                                 int*          found,
                                 int*          total_matches,
                                 bool*         truncated,
                                 csilk_json_t* matches,
                                 int           spill_fd,
                                 size_t        spill_max_bytes,
                                 size_t*       spill_bytes);
