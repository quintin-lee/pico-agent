#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Fold verbose build/test output while preserving error blocks and
 *        summaries. Returns a heap string (caller frees); short input is copied
 *        unchanged. The returned text is bounded around `budget` bytes.
 */
char* coding_output_sanitize(const char* text, size_t len, size_t budget, size_t* out_len);

#ifdef __cplusplus
}
#endif
