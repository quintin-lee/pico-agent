#pragma once

#include "services/ai/coding/tools/coding_tools_diff_priv.h"

void  coding_tools_diff_priv_strip_trailing_cr(coding_diff_line_vec_t* lv);
char* coding_tools_diff_priv_join_lines_ex(const coding_diff_line_vec_t* lv,
                                           bool                          trailing_nl,
                                           bool                          use_crlf,
                                           size_t*                       out_len);
