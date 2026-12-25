#pragma once

#include <stdbool.h>
#include <stdint.h>

void ai_summary_priv_stage_result(int64_t     session_id,
                                  int64_t     user_id,
                                  const char* text,
                                  int         completion_tokens,
                                  bool        is_topic);
void ai_summary_priv_clear_pending(void);
