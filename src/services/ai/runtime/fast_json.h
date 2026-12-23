#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Escape raw text in place per RFC 8259 into a destination buffer
 *
 * @param src start pointer of raw string
 * @param src_len raw string length
 * @param dst destination buffer
 * @param dst_cap max capacity of destination buffer (must keep at least 1 byte for '\0')
 * @return int number of characters written (excluding trailing '\0'); -1 if buffer is too small
 */
int ai_json_escape_fast(const char* src, size_t src_len, char* dst, size_t dst_cap);

#ifdef __cplusplus
}
#endif
