#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Record a bounded per-file content snapshot after a successful write.
 *        The history is in-memory, content-addressed by canonical path, and
 *        evicts oldest versions/files to stay under fixed memory limits.
 */
void coding_edit_history_record(const char* path, const char* content, size_t len);

/**
 * @brief Attempt to rebase a unified patch that no longer applies to the
 *        current file content by replaying it on a recent snapshot and doing a
 *        line-based 3-way merge.
 *
 * @return true when the merge succeeds and out_new/out_len are set.
 */
bool coding_edit_history_rebase(const char* path,
                                const char* current_content,
                                size_t      current_len,
                                const char* patch_text,
                                char**      out_new,
                                size_t*     out_len,
                                char*       info,
                                size_t      info_sz);

/** Drop all recorded snapshots (primarily for tests). */
void coding_edit_history_clear(void);

/**
 * @brief Apply a unified patch to current_content, retrying with a 3-way
 *        rebase against a recorded snapshot when the direct apply fails.
 *
 * @return true when out_new/out_len hold the applied (possibly rebased) text.
 */
bool coding_edit_history_apply_patch(const char* path,
                                     const char* current_content,
                                     size_t      current_len,
                                     const char* patch_text,
                                     char**      out_new,
                                     size_t*     out_len,
                                     bool*       out_rebased,
                                     char*       err_buf,
                                     size_t      err_cap);

#ifdef __cplusplus
}
#endif
