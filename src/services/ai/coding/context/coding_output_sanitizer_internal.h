#ifndef PICO_AGENT_CODING_OUTPUT_SANITIZER_INTERNAL_H
#define PICO_AGENT_CODING_OUTPUT_SANITIZER_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>

/* Shared growable byte buffer used by the output sanitizers. */
typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} os_buf_t;

bool os_buf_reserve(os_buf_t* b, size_t add);
bool os_buf_append_n(os_buf_t* b, const char* s, size_t n);

/* Strip ANSI escapes and normalize CR/CRLF into plain newlines. Returns a
 * heap NUL-terminated string; *out_len receives its byte length. */
char* os_normalize(const char* text, size_t len, size_t* out_len);

#endif /* PICO_AGENT_CODING_OUTPUT_SANITIZER_INTERNAL_H */