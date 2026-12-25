#pragma once

#include "cli/tui/coding_tui_priv.h"

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

typedef struct {
    size_t start;
    size_t end;
} coding_tui_render_comp_line_t;

void coding_tui_render_priv_build_header_strings(const tui_app_t* app,
                                                 bool             show_git,
                                                 bool             show_effort,
                                                 bool             ws_on,
                                                 bool             ap_pending,
                                                 bool             ui_pending,
                                                 bool             running,
                                                 bool             shell_run,
                                                 bool             web_run,
                                                 time_t           turn_start,
                                                 int              spin,
                                                 const char*      mode_name,
                                                 char*            header_left,
                                                 size_t           header_cap,
                                                 char*            status_right,
                                                 size_t           status_cap);

void coding_tui_render_priv_append_header_and_sep(sbuf_t*            frame,
                                                  const tui_app_t*   app,
                                                  const tui_theme_t* th,
                                                  int                header_rows,
                                                  int                rows,
                                                  int                cols,
                                                  int*               cur_row,
                                                  const char*        header_left,
                                                  const char*        status_right,
                                                  bool               ap_pending,
                                                  bool               running);

void coding_tui_render_priv_append_popup_rows(sbuf_t*            frame,
                                              const tui_app_t*   app,
                                              const tui_theme_t* th,
                                              popup_kind_t       pkind,
                                              const int*         hint_indices,
                                              int                hint_vis,
                                              int                rows,
                                              int                cols,
                                              int*               cur_row);

void coding_tui_render_priv_append_status_and_queued(sbuf_t*            frame,
                                                     const tui_app_t*   app,
                                                     const tui_theme_t* th,
                                                     int                status_vis,
                                                     int                queued_vis,
                                                     bool               dock_shows_plan,
                                                     time_t             turn_start,
                                                     int                spin,
                                                     int                rows,
                                                     int                cols,
                                                     int*               cur_row);

int coding_tui_render_priv_build_composer_lines(const char*                    buf,
                                                size_t                         blen,
                                                size_t                         cur,
                                                int                            avail,
                                                coding_tui_render_comp_line_t* lines,
                                                int                            max_lines,
                                                int*                           out_cur_line,
                                                int*                           out_cur_col);

void coding_tui_render_priv_append_composer(sbuf_t*                              frame,
                                            const tui_app_t*                     app,
                                            const tui_theme_t*                   th,
                                            int                                  comp_sep_rows,
                                            int                                  vis_clines,
                                            int                                  comp_scroll,
                                            int                                  total_clines,
                                            const coding_tui_render_comp_line_t* clines,
                                            const char*                          prompt_pfx,
                                            int                                  pfx_w,
                                            const char*                          comp_text,
                                            size_t                               comp_len,
                                            int                                  comp_avail,
                                            bool                                 ap_pending,
                                            bool                                 ui_pending,
                                            bool                                 running,
                                            int                                  rows,
                                            int                                  cols,
                                            int*                                 cur_row,
                                            int*                                 out_first_comp_row);

/* Requires app->state_lock held (may clear expired app->toast_msg). */
void coding_tui_render_priv_append_footer(sbuf_t*            frame,
                                          tui_app_t*         app,
                                          const tui_theme_t* th,
                                          bool               running,
                                          bool               ap_pending,
                                          bool               ui_pending,
                                          bool               expand,
                                          bool               show_tokens,
                                          int                rows,
                                          int                cols,
                                          int*               cur_row);
