#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CODING_ARTIFACT_ID_LEN 16
#define CODING_ARTIFACT_ID_HEX 16
#define CODING_ARTIFACT_MAX_BYTES (8u * 1024u * 1024u)
#define CODING_ARTIFACT_SESSION_MAX_BYTES (32u * 1024u * 1024u)
#define CODING_ARTIFACT_SESSION_MAX_FILES 512

/**
 * @brief Adaptive inline tool-output budget (bytes) for a model's context window.
 *        Scales log-linearly from 40 KiB at <=256K windows to 50 KiB at >=1M.
 */
size_t coding_artifact_adaptive_budget(const char* model_name);

/**
 * @brief Store content-addressed output under the per-session artifact directory.
 *        Inputs above CODING_ARTIFACT_MAX_BYTES are truncated to the cap.
 * @return true on success (id and path filled).
 */
bool coding_artifact_store(int64_t      user_id,
                           int64_t      session_id,
                           const char*  data,
                           size_t       len,
                           char*        id_out,
                           size_t       id_sz,
                           char*        path_out,
                           size_t       path_sz);

/** Store the contents of a log file (bounded to CODING_ARTIFACT_MAX_BYTES). */
bool coding_artifact_store_file(int64_t     user_id,
                                int64_t     session_id,
                                const char* file_path,
                                char*       id_out,
                                size_t      id_sz,
                                char*       path_out,
                                size_t      path_sz);

/**
 * @brief Read a byte slice of a stored artifact.
 * @return 0 on success (out is NUL-terminated heap string), -1 on error.
 */
int coding_artifact_read(int64_t      user_id,
                         int64_t      session_id,
                         const char*  id,
                         size_t       offset,
                         size_t       max_bytes,
                         char**       out,
                         size_t*      out_len,
                         size_t*      total_len);

/**
 * @brief Build a preview with head/tail bytes plus a read-back marker.
 *        Proportions: 40/60 on success, 25/75 on failure (more tail for stacks).
 *        Caller frees. Returns NULL on allocation failure.
 */
char* coding_artifact_preview(const char* content,
                              size_t      len,
                              size_t      budget,
                              bool        success,
                              const char* id);

/** Delete stale/oversized artifacts for a session (best effort). */
void coding_artifact_cleanup(int64_t user_id, int64_t session_id);

#ifdef __cplusplus
}
#endif
