#pragma once

#include "cli/session/coding_session.h"

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} pico_cs_buf_t;

void  pico_cs_buf_append_n(pico_cs_buf_t* b, const char* s, size_t n);
void  pico_cs_buf_append(pico_cs_buf_t* b, const char* s);
int   pico_cs_ensure_dir_recursive(const char* dir_path, mode_t mode);
int   pico_cs_write_file_atomic_mode(const char* path, const char* data, size_t len, mode_t mode);
char* pico_cs_read_file_limited(const char* path, size_t max_bytes, size_t* out_len, bool* out_truncated);
