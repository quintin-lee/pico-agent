#pragma once

#include "csilk/csilk.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Extract a compact symbol/section outline with 1-based [start_line, end_line] ranges.
 *
 * Supports C/C++/H, JS/TS/JSX/TSX/Vue/Svelte, Python, Go, Rust, Markdown, and JSON.
 */
int coding_outline_file(const char*    filepath,
                        int            max_symbols,
                        csilk_json_t** out_symbols,
                        int*           out_total_lines,
                        bool*          out_truncated,
                        char*          err_buf,
                        size_t         err_cap);

#ifdef __cplusplus
}
#endif
