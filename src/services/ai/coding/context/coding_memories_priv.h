#pragma once

#include "services/ai/coding/context/coding_memories.h"
#include "csilk/core/json/json.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

void          coding_memories_priv_lock(void);
void          coding_memories_priv_unlock(void);
void          coding_memories_priv_set_err(char* err_buf, size_t err_cap, const char* msg);
bool          coding_memories_priv_get_store_path(char*  out_dir,
                                                  size_t dir_cap,
                                                  char*  out_file,
                                                  size_t file_cap);
void          coding_memories_priv_canonical_ws_key(const char* ws_root,
                                                    char*       out_key,
                                                    size_t      cap);
csilk_json_t* coding_memories_priv_load_doc_locked(const char* file_path);
int           coding_memories_priv_save_doc_locked(const char*         dir_path,
                                                   const char*         file_path,
                                                   const csilk_json_t* arr);
void          coding_memories_priv_parse_entry(const csilk_json_t*    o,
                                               coding_memory_entry_t* out);
/* Lowercase + collapse whitespace + trim (dedup key for the DB store). */
void          coding_memories_priv_normalize_text(const char* src, char* dst, size_t cap);
