#pragma once

#include "services/ai/coding/tools/coding_tools_priv.h"

#include <stdint.h>
#include <stdio.h>

#define READ_FILE_DEFAULT_MAX_LINES  400
#define READ_FILE_MAX_BYTES          32768
#define READ_FILE_MAX_LINE_BYTES     2048
#define LIST_DIR_DEFAULT_MAX_ENTRIES 150

char* coding_tools_fs_priv_exec_read_file_indentation(const char*         workspace_root,
                                                      const char*         resolved,
                                                      FILE*               fp,
                                                      int64_t             start_line_fallback,
                                                      int64_t             limit_fallback,
                                                      const csilk_json_t* ind_obj);
