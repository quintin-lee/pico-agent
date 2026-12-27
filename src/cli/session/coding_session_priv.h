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
void  pico_fmt_single_line_ellipsis(const char* src, char* out, size_t cap, size_t max_chars);

/* coding_session.c (main) */
extern bool    pico_cs_get_session_dir(char* out, size_t cap);
extern bool    pico_cs_is_safe_session_id(const char* id);
extern int     pico_cs_lock_path(const char* path, bool exclusive);
extern void    pico_cs_unlock_path(int fd);
extern int     pico_cs_save_unlocked(const pico_cli_session_meta_t* meta, const csilk_json_t* history);
extern csilk_json_t* pico_cs_clone_json_array_mutable(const csilk_json_t* arr);
extern void    pico_cs_derive_session_title(const csilk_json_t* history, char* out, size_t cap);

/* coding_session_ops.c */
extern void    pico_cs_parse_session_meta(const csilk_json_t* root, pico_cli_session_meta_t* out_meta);
extern int     pico_cs_resolve_session_file(const char* id_or_prefix, char* out_path, size_t cap);
extern int     pico_cs_load_file_unlocked(const char* path, pico_cli_session_meta_t* out_meta, csilk_json_t** out_history);

/* coding_session_history.c: legacy input-history JSONL path (PICO_AGENT_HISTORY_FILE
 * override, else <session_dir>/history.jsonl, else $HOME/.pico-agent/history.jsonl). */
extern bool    pico_cli_history_file_path(char* out, size_t cap);
