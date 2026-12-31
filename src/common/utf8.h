#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Longest prefix length of a valid UTF-8 string that fits in max_bytes
 *        without ending in the middle of a multi-byte code point.
 */
size_t pico_utf8_prefix_len(const char* s, size_t max_bytes);

/**
 * @brief Copy src into dst[cap], truncating at a UTF-8 code point boundary.
 */
void pico_utf8_copy(char* dst, size_t cap, const char* src);

/**
 * @brief Trim an incomplete trailing UTF-8 sequence from a buffer of known len.
 * @return Safe byte length <= len (the byte at the returned offset can be
 *         overwritten with NUL by capped file readers).
 */
size_t pico_utf8_trim_incomplete(const char* s, size_t len);

#ifdef __cplusplus
}
#endif
