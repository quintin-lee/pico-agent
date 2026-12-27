#pragma once

#include <stdbool.h>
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

/**
 * @brief Failure-aware sanitizer for build/test output (JeikCode-style).
 *
 * When `is_failure` is true the first error marker is located and everything
 * from there on is preserved VERBATIM (errors, panics, tracebacks, line
 * numbers); only the noise BEFORE the first failure (compilation-progress
 * rolls, compiler-warning blocks, passed-test lines) is condensed, and a
 * recall hint pointing at `artifact_id` is emitted at the fold so the model
 * can fetch the full log via read_artifact. When `is_failure` is false, the
 * repetitive progress/warning noise is condensed while the tail stays intact.
 *
 * Falls back to `coding_output_sanitize` when there is nothing worth folding.
 * Returns a heap string (caller frees) or NULL on allocation failure.
 */
char* coding_output_sanitize_failure(const char* text,
                                     size_t      len,
                                     size_t      budget,
                                     bool        is_failure,
                                     const char* artifact_id,
                                     size_t*     out_len);

#ifdef __cplusplus
}
#endif
