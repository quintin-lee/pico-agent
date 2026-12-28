#pragma once

#include "cli/tui/coding_tui_priv.h"

#include <stdbool.h>
#include <stddef.h>

/* coding_tui_input_process.c */
void tui_process_in_buf(tui_app_t* app, bool flush_esc);
void tui_handle_input_buf(tui_app_t* app, const char* buf, size_t n);

/* coding_tui_input_dispatch.c */
void tui_dispatch_event(tui_app_t* app, const tui_event_t* ev);

bool coding_tui_input_dispatch_priv_paste(tui_app_t* app, const tui_event_t* ev);
void coding_tui_input_dispatch_priv_approval(tui_app_t*         app,
                                             const tui_event_t* ev,
                                             bool               ap_fb,
                                             int                ap_btn);
void coding_tui_input_dispatch_priv_user_input(tui_app_t*         app,
                                               const tui_event_t* ev,
                                               bool               ui_custom,
                                               int                ui_q_idx,
                                               int                ui_q_cnt,
                                               int                ui_opt_sel,
                                               int                ui_opt_cnt);
void coding_tui_input_dispatch_priv_modal(tui_app_t* app, const tui_event_t* ev);
