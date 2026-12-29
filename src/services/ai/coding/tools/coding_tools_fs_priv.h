#pragma once

#include "services/ai/coding/tools/coding_tools_priv.h"

#include <stdint.h>
#include <stdio.h>

#define READ_FILE_DEFAULT_MAX_LINES  600
#define READ_FILE_MAX_BYTES          65536
#define READ_FILE_MAX_LINE_BYTES     2048
#define LIST_DIR_DEFAULT_MAX_ENTRIES 150

char* coding_tools_fs_priv_exec_read_file_indentation(const char*         workspace_root,
                                                      const char*         resolved,
                                                      FILE*               fp,
                                                      int64_t             start_line_fallback,
                                                      int64_t             limit_fallback,
                                                      const csilk_json_t* ind_obj,
                                                      const char*         encoding);

char* coding_tools_fs_priv_exec_read_file_batch(const ai_tool_context_t* ctx,
                                                const csilk_json_t*      paths_arr,
                                                int64_t                  start_line,
                                                int64_t                  end_line,
                                                int64_t                  limit_arg);
