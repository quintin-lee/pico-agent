#include "cli/tui/coding_tui_input_dispatch_priv.h"
#include "cli/session/coding_session_notify.h"

#include <pthread.h>
#include <string.h>
#include <time.h>

static void
tui_dispatch_event(tui_app_t* app, const tui_event_t* ev)
{
    if (coding_tui_input_dispatch_priv_paste(app, ev)) {
        return;
    }

    pthread_mutex_lock(&app->state_lock);
    bool ap_pending = app->approval_pending;
    bool ap_fb = app->approval_feedback_mode;
    int  ap_btn = app->approval_btn_idx;
    pthread_mutex_unlock(&app->state_lock);

    /* Approval overlay: allow scrolling transcript in both normal & feedback modes */
    if (ap_pending) {
        coding_tui_input_dispatch_priv_approval(app, ev, ap_fb, ap_btn);
        return;
    }

    /* Interactive request_user_input overlay */
    pthread_mutex_lock(&app->state_lock);
    bool ui_pending = app->user_input_pending && !ap_pending;
    bool ui_custom = app->ui_custom_mode;
    int  ui_q_idx = app->ui_q_idx;
    int  ui_q_cnt = app->ui_q_count;
    int  ui_opt_sel = app->ui_opt_sel;
    int  ui_opt_cnt = (ui_q_idx >= 0 && ui_q_idx < 3) ? app->ui_questions[ui_q_idx].opt_count : 0;
    pthread_mutex_unlock(&app->state_lock);

    if (ui_pending) {
        coding_tui_input_dispatch_priv_user_input(
            app, ev, ui_custom, ui_q_idx, ui_q_cnt, ui_opt_sel, ui_opt_cnt);
        return;
    }

    /* Interactive modal pickers */
    if (app->modal_kind != MODAL_NONE) {
        coding_tui_input_dispatch_priv_modal(app, ev);
        return;
    }

    if (ev->kind != EV_MOUSE_LEFT_DOWN && ev->kind != EV_MOUSE_LEFT_DRAG &&
        ev->kind != EV_MOUSE_LEFT_UP && ev->kind != EV_MOUSE_WHEEL_UP &&
        ev->kind != EV_MOUSE_WHEEL_DOWN && ev->kind != EV_MOUSE_OTHER) {
        tui_sel_clear(app);
    }

    switch (ev->kind) {
    case EV_ESC: {
        int          dummy_idx[TUI_MAX_POPUP_ITEMS];
        int          pcnt = 0;
        popup_kind_t pk = tui_update_popup(app, dummy_idx, &pcnt);
        if (pk != POPUP_NONE) {
            app->popup_dismissed = true;
        } else if (app->input.len > 0) {
            sb_clear(&app->input);
            app->cursor = 0;
        } else if (app->queued_prompt.len > 0) {
            sb_clear(&app->queued_prompt);
        } else if (tui_is_running(app)) {
            tui_request_cancel_active(app, true);
            app->last_idle_esc_ms = 0;
        } else {
            int64_t now_ms = tui_monotonic_ms();
            if (app->last_idle_esc_ms > 0 && now_ms - app->last_idle_esc_ms <= 600 &&
                app->undo_stack.turn_count > 0) {
                app->last_idle_esc_ms = 0;
                tui_modal_open_rewind(app);
            } else {
                app->last_idle_esc_ms = now_ms;
            }
        }
        app->dirty = true;
        break;
    }
    case EV_SHIFT_TAB:
        tui_cycle_mode(app);
        break;
    case EV_NEWLINE:
        tui_insert_bytes(app, "\n", 1);
        break;
    case EV_ENTER:
        if (app->cursor > 0 && app->input.data && app->input.data[app->cursor - 1] == '\\') {
            tui_delete_prev_char(app);
            tui_insert_bytes(app, "\n", 1);
        } else {
            int          pidx[TUI_MAX_POPUP_ITEMS];
            int          pcnt = 0;
            popup_kind_t pk = tui_update_popup(app, pidx, &pcnt);
            const char*  inp = app->input.data ? app->input.data : "";
            if (pk == POPUP_SLASH && pcnt > 0 &&
                (app->popup_sel > 0 || !is_exact_slash_cmd(inp))) {
                int         sel = (app->popup_sel >= 0 && app->popup_sel < pcnt) ? app->popup_sel : 0;
                const char* cmd = k_slash_cmds[pidx[sel]].cmd;
                size_t      clen = strlen(cmd);
                sb_clear(&app->input);
                sb_append(&app->input, cmd);
                app->cursor = app->input.len;
                app->popup_sel = 0;
                if (clen > 0 && cmd[clen - 1] != ' ') {
                    tui_submit_input(app);
                } else {
                    app->dirty = true;
                }
            } else {
                tui_submit_input(app);
            }
        }
        break;
    case EV_TAB:
        tui_accept_popup(app);
        break;
    case EV_BACKSPACE:
        tui_delete_prev_char(app);
        break;
    case EV_DELETE:
        tui_delete_curr_char(app);
        break;
    case EV_UP: {
        int          dummy_idx[TUI_MAX_POPUP_ITEMS];
        int          pcnt = 0;
        popup_kind_t pk = tui_update_popup(app, dummy_idx, &pcnt);
        if (pk != POPUP_NONE && pcnt > 1) {
            app->popup_sel = (app->popup_sel + pcnt - 1) % pcnt;
            app->dirty = true;
        } else if (app->input.len == 0 &&
                   (app->scroll_offset > 0 || (app->hist_count == 0 && app->last_max_scroll > 0))) {
            tui_scroll_by(app, 2);
        } else if (!tui_move_cursor_vertical(app, -1)) {
            tui_history_move(app, -1);
        }
        break;
    }
    case EV_DOWN: {
        int          dummy_idx[TUI_MAX_POPUP_ITEMS];
        int          pcnt = 0;
        popup_kind_t pk = tui_update_popup(app, dummy_idx, &pcnt);
        if (pk != POPUP_NONE && pcnt > 1) {
            app->popup_sel = (app->popup_sel + 1) % pcnt;
            app->dirty = true;
        } else if (app->input.len == 0 && app->scroll_offset > 0) {
            tui_scroll_by(app, -2);
        } else if (!tui_move_cursor_vertical(app, 1)) {
            tui_history_move(app, 1);
        }
        break;
    }
    case EV_LEFT:
        if (app->input.data && app->cursor > 0) {
            app->cursor = utf8_prev_char(app->input.data, app->cursor);
            app->dirty = true;
        }
        break;
    case EV_RIGHT:
        if (app->input.data && app->cursor < app->input.len) {
            app->cursor = utf8_next_char(app->input.data, app->input.len, app->cursor, NULL);
            app->dirty = true;
        }
        break;
    case EV_WORD_LEFT:
        tui_move_word_left(app);
        break;
    case EV_WORD_RIGHT:
        tui_move_word_right(app);
        break;
    case EV_DELETE_WORD_RIGHT:
        tui_delete_next_word(app);
        break;
    case EV_HOME:
        if (app->input.len == 0) {
            tui_scroll_by(app, app->last_max_scroll);
        } else {
            app->cursor = 0;
            app->dirty = true;
        }
        break;
    case EV_END:
        if (app->input.len == 0) {
            pthread_mutex_lock(&app->state_lock);
            app->scroll_offset = 0;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        } else {
            app->cursor = app->input.len;
            app->dirty = true;
        }
        break;
    case EV_PGUP:
    case EV_CTRL_B:
    case EV_ALT_V:
        tui_scroll_by(app, app->rows > 10 ? app->rows - 8 : 5);
        break;
    case EV_PGDN:
        tui_scroll_by(app, -(app->rows > 10 ? app->rows - 8 : 5));
        break;
    case EV_MOUSE_WHEEL_UP:
    case EV_SCROLL_UP_LINE:
        tui_scroll_by(app, 3);
        break;
    case EV_ALT_UP:
        if (app->queued_prompt.len > 0 && app->input.len == 0 && app->scroll_offset == 0) {
            sb_clear(&app->input);
            sb_append_n(&app->input, app->queued_prompt.data, app->queued_prompt.len);
            app->cursor = app->input.len;
            sb_clear(&app->queued_prompt);
            app->dirty = true;
        } else {
            tui_scroll_by(app, 3);
        }
        break;
    case EV_MOUSE_WHEEL_DOWN:
    case EV_SCROLL_DOWN_LINE:
    case EV_ALT_DOWN:
        tui_scroll_by(app, -3);
        break;
    case EV_ALT_M: {
        pthread_mutex_lock(&app->state_lock);
        app->mouse_scroll_enabled = !app->mouse_scroll_enabled;
        bool on = app->mouse_scroll_enabled;
        tui_sel_clear_locked(app);
        pthread_mutex_unlock(&app->state_lock);
        tui_apply_mouse_scroll_seq(on);
        tui_add_system_msg(app,
                           on ? "SGR mouse capture: ON (drag to select & auto-copy; Alt+M or /mouse off for native drag + alt-scroll)"
                              : "SGR mouse capture: OFF (native drag selection + terminal alternate-scroll enabled)");
        break;
    }
    case EV_ALT_R:
        tui_retry_last_failed_turn(app);
        break;
    case EV_CTRL_C: {
        pthread_mutex_lock(&app->state_lock);
        bool running = app->turn_running;
        pthread_mutex_unlock(&app->state_lock);
        if (running) {
            tui_request_cancel_active(app, true);
        }
        if (!running) {
            if (app->input.len > 0) {
                sb_clear(&app->input);
                app->cursor = 0;
                app->ctrl_c_warned = false;
            } else if (app->ctrl_c_warned) {
                app->quit_requested = true;
            } else {
                app->ctrl_c_warned = true;
            }
        }
        app->dirty = true;
        break;
    }
    case EV_CTRL_D:
        if (app->input.len == 0) {
            app->quit_requested = true;
            tui_request_cancel_active(app, false);
        } else {
            tui_delete_curr_char(app);
        }
        break;
    case EV_CTRL_L:
        app->dirty = true;
        break;
    case EV_CTRL_O:
        pthread_mutex_lock(&app->state_lock);
        app->expand_outputs = !app->expand_outputs;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        break;
    case EV_CTRL_T:
        pthread_mutex_lock(&app->state_lock);
        app->show_thinking = !app->show_thinking;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        break;
    case EV_CTRL_A:
        app->cursor = 0;
        app->dirty = true;
        break;
    case EV_CTRL_E:
        app->cursor = app->input.len;
        app->dirty = true;
        break;
    case EV_CTRL_F:
        tui_modal_open_find(app);
        break;
    case EV_CTRL_Z:
        tui_suspend_to_shell(app);
        break;
    case EV_CTRL_U:
        if (app->input.data && app->cursor > 0) {
            memmove(app->input.data, app->input.data + app->cursor, app->input.len - app->cursor + 1);
            app->input.len -= app->cursor;
            app->cursor = 0;
            app->dirty = true;
        }
        break;
    case EV_CTRL_K:
        if (app->input.data) {
            app->input.data[app->cursor] = '\0';
            app->input.len = app->cursor;
            app->dirty = true;
        }
        break;
    case EV_CTRL_W:
    case EV_DELETE_WORD_LEFT:
        if (app->input.data && app->cursor > 0) {
            size_t p = app->cursor;
            while (p > 0 && (app->input.data[p - 1] == ' ' || app->input.data[p - 1] == '\t' ||
                             app->input.data[p - 1] == '\n')) {
                p--;
            }
            while (p > 0 && app->input.data[p - 1] != ' ' && app->input.data[p - 1] != '\t' &&
                   app->input.data[p - 1] != '\n') {
                p = utf8_prev_char(app->input.data, p);
            }
            memmove(app->input.data + p, app->input.data + app->cursor, app->input.len - app->cursor + 1);
            app->input.len -= (app->cursor - p);
            app->cursor = p;
            app->dirty = true;
        }
        break;
    case EV_CTRL_Y: {
        bool had_comp_sel = false;
        char* comp_sel = NULL;
        pthread_mutex_lock(&app->state_lock);
        if (app->sel_active && app->sel_in_composer) {
            comp_sel = tui_sel_comp_extract_locked(app);
            had_comp_sel = true;
            app->sel_active = false;
        }
        pthread_mutex_unlock(&app->state_lock);
        if (had_comp_sel) {
            if (comp_sel && comp_sel[0] != '\0') {
                size_t len = strlen(comp_sel);
                size_t char_count = tui_count_utf8_chars(comp_sel, len);
                pico_cli_osc52_copy(comp_sel, len);
                pthread_mutex_lock(&app->state_lock);
                snprintf(app->toast_msg,
                         sizeof(app->toast_msg),
                         " Copied %zu chars (OSC52)",
                         char_count);
                app->toast_until_ms = tui_monotonic_ms() + 2000;
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
                tui_copy_to_clipboard_async(app, comp_sel, len, char_count);
            } else {
                pthread_mutex_lock(&app->state_lock);
                snprintf(app->toast_msg, sizeof(app->toast_msg), " Nothing to copy");
                app->toast_until_ms = tui_monotonic_ms() + 1500;
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            }
            free(comp_sel);
            break;
        }
        free(comp_sel);
        if (app->input.len > 0 && app->input.data) {
            char* copy = tui_expand_paste_pills(app, app->input.data);
            if (copy) {
                size_t len = strlen(copy);
                size_t char_count = tui_count_utf8_chars(copy, len);
                pico_cli_osc52_copy(copy, len);
                pthread_mutex_lock(&app->state_lock);
                snprintf(app->toast_msg,
                         sizeof(app->toast_msg),
                         " Copied %zu chars (OSC52)",
                         char_count);
                app->toast_until_ms = tui_monotonic_ms() + 2000;
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
                tui_copy_to_clipboard_async(app, copy, len, char_count);
                free(copy);
            }
        } else {
            pthread_mutex_lock(&app->state_lock);
            snprintf(app->toast_msg, sizeof(app->toast_msg), " Nothing to copy");
            app->toast_until_ms = tui_monotonic_ms() + 1500;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        }
        break;
    }
    case EV_CTRL_R:
        tui_modal_open_hist_search(app);
        break;
    case EV_CTRL_G:
        tui_open_external_editor(app);
        break;
    case EV_CTRL_P:
        tui_history_move(app, -1);
        break;
    case EV_CTRL_N:
        tui_history_move(app, 1);
        break;
    case EV_CHAR:
        if (ev->utf8_len > 0) {
            tui_insert_bytes(app, ev->utf8, ev->utf8_len);
        }
        break;
    case EV_MOUSE_LEFT_DOWN:
        tui_sel_on_mouse_down(app, ev->mouse_col, ev->mouse_row);
        break;
    case EV_MOUSE_LEFT_DRAG:
        tui_sel_on_mouse_drag(app, ev->mouse_col, ev->mouse_row);
        break;
    case EV_MOUSE_LEFT_UP:
        tui_sel_on_mouse_up(app, ev->mouse_col, ev->mouse_row);
        break;
    case EV_FOCUS_IN:
        pico_cli_notify_set_focus(1);
        break;
    case EV_FOCUS_OUT:
        pico_cli_notify_set_focus(0);
        break;
    case EV_MOUSE_OTHER:
    case EV_UNKNOWN_SEQ:
    case EV_NONE:
    default:
        break;
    }
}

void
tui_process_in_buf(tui_app_t* app, bool flush_esc)
{
    size_t consumed_total = 0;
    while (consumed_total < app->in_len && !app->quit_requested) {
        tui_event_t ev;
        size_t      c = tui_decode_one_event(
            app, app->in_buf + consumed_total, app->in_len - consumed_total, &ev, flush_esc);
        if (c == 0) {
            break;
        }
        consumed_total += c;
        app->esc_pending = false;
        /* Detect terminal alternate-scroll (?1007h) mouse-wheel arrow bursts (e.g. 3x Up/Down in one read) */
        if (!app->in_paste && app->modal_kind == MODAL_NONE && (ev.kind == EV_UP || ev.kind == EV_DOWN)) {
            int    burst = 1;
            size_t peek = consumed_total;
            while (peek < app->in_len) {
                tui_event_t next_ev;
                size_t      nc = tui_decode_one_event(
                    app, app->in_buf + peek, app->in_len - peek, &next_ev, false);
                if (nc == 0 || next_ev.kind != ev.kind) {
                    break;
                }
                peek += nc;
                burst++;
            }
            if (burst >= 2) {
                consumed_total = peek;
                tui_scroll_by(app, (ev.kind == EV_UP) ? burst : -burst);
                continue;
            }
        }
        tui_dispatch_event(app, &ev);
    }
    if (consumed_total > 0) {
        size_t rem = app->in_len - consumed_total;
        if (rem > 0) {
            memmove(app->in_buf, app->in_buf + consumed_total, rem);
        }
        app->in_len = rem;
    }
    if (app->in_len > 0 && !flush_esc) {
        if (!app->esc_pending) {
            app->esc_pending = true;
            clock_gettime(CLOCK_MONOTONIC, &app->esc_since);
        }
    } else {
        app->esc_pending = false;
    }
}

void
tui_handle_input_buf(tui_app_t* app, const char* buf, size_t n)
{
    size_t off = 0;
    while (off < n && !app->quit_requested) {
        size_t space = TUI_IN_BUF_CAP - app->in_len;
        if (space == 0) {
            tui_process_in_buf(app, true);
            space = TUI_IN_BUF_CAP - app->in_len;
            if (space == 0) {
                app->in_len = 0;
                space = TUI_IN_BUF_CAP;
            }
        }
        size_t take = (n - off < space) ? (n - off) : space;
        memcpy(app->in_buf + app->in_len, buf + off, take);
        app->in_len += take;
        off += take;
        tui_process_in_buf(app, false);
    }
}
