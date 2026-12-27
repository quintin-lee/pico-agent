#pragma once

#include <stddef.h>
#include <stdint.h>

bool coding_artifact_is_valid_id(const char* id);
int  coding_artifact_session_dir(int64_t user_id,
                                 int64_t session_id,
                                 char*   out,
                                 size_t  out_sz);
int  coding_artifact_path(int64_t     user_id,
                          int64_t     session_id,
                          const char* id,
                          char*       out,
                          size_t      out_sz);
