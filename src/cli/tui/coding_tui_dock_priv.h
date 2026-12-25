#pragma once

#include "cli/tui/coding_tui_priv.h"

#include <stddef.h>
#include <stdint.h>

void coding_tui_dock_priv_sanitize_one_line(const char* src, sbuf_t* out);
void coding_tui_dock_priv_push_border(vlines_t*          vl,
                                      const char*        corner,
                                      const char*        title,
                                      const char*        title_style,
                                      int                cols,
                                      const tui_theme_t* th);
void coding_tui_dock_priv_push_plan_step(vlines_t*          vl,
                                         const char*        status,
                                         const char*        step,
                                         int                cols,
                                         const tui_theme_t* th);
void coding_tui_dock_priv_push_overflow(vlines_t*          vl,
                                        const char*        msg,
                                        int                cols,
                                        const tui_theme_t* th);
void coding_tui_dock_priv_push_subagent_row(vlines_t*                     vl,
                                            const coding_subagent_info_t* sa,
                                            int                           cols,
                                            int                           spinner_idx,
                                            int64_t                       now_sec,
                                            const tui_theme_t*            th);
void coding_tui_dock_priv_format_sa_title(size_t running_sa,
                                          size_t done_sa,
                                          size_t failed_sa,
                                          char*  out,
                                          size_t cap);
