#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CODING_FILE_ENCODING_UTF8 = 1,
    CODING_FILE_ENCODING_UTF8_BOM = 2,
    CODING_FILE_ENCODING_GBK = 3,
    CODING_FILE_ENCODING_GB18030 = 4,
    CODING_FILE_ENCODING_UTF16LE = 5,
    CODING_FILE_ENCODING_UTF16BE = 6,
} coding_file_encoding_t;

typedef enum {
    CODING_FILE_ENCODING_LOAD_OK = 0,
    CODING_FILE_ENCODING_LOAD_READ_ERROR = 1,
    CODING_FILE_ENCODING_LOAD_DECODE_ERROR = 2,
} coding_file_encoding_load_status_t;

const char* coding_file_encoding_name(coding_file_encoding_t enc);

/**
 * @brief Read a regular file (up to max_bytes) and decode it to UTF-8.
 *        Sets out_enc/out_utf8/out_len on success.
 */
coding_file_encoding_load_status_t coding_file_encoding_load_file(const char*             path,
                                                                  size_t                  max_bytes,
                                                                  coding_file_encoding_t* out_enc,
                                                                  char**                  out_utf8,
                                                                  size_t*                 out_len,
                                                                  char*                   err,
                                                                  size_t                  err_cap);

/**
 * @brief Decode raw file bytes into UTF-8, auto-detecting UTF-8 (with/without
 *        BOM), UTF-16LE/BE (with BOM), GBK and GB18030.
 *
 * Binary or unrecognised data fails with an error containing "binary".
 * On success `*out_utf8` is NUL-terminated and owned by the caller.
 */
bool coding_file_encoding_decode(const char*            raw,
                                 size_t                 raw_len,
                                 coding_file_encoding_t* out_enc,
                                 char**                 out_utf8,
                                 size_t*                out_len,
                                 char*                  err,
                                 size_t                 err_cap);

/**
 * @brief Encode UTF-8 text back into `enc`. Characters that cannot be
 *        represented in the target encoding cause an explicit failure (no
 *        lossy substitution).
 */
bool coding_file_encoding_encode(coding_file_encoding_t enc,
                                 const char*            utf8,
                                 size_t                 utf8_len,
                                 char**                 out_bytes,
                                 size_t*                out_len,
                                 char*                  err,
                                 size_t                 err_cap);

#ifdef __cplusplus
}
#endif
