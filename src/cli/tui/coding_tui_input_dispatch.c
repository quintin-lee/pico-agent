#include "cli/tui/coding_tui_priv.h"
#include "cli/config/coding_config.h"
#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static void
tui_modal_sync_theme_preview(tui_app_t* app)
{
    if (!app || app->modal_kind != MODAL_THEME) {
        return;
    }
    int idx_map[256];
    int fcnt = tui_modal_filtered_indices(app, idx_map, 256);
    pthread_mutex_lock(&app->state_lock);
    if (fcnt > 0) {
        int sel = app->modal_sel;
        if (sel < 0) {
            sel = 0;
        }
        if (sel >= fcnt) {
            sel = fcnt - 1;
        }
        const char* val = app->modal_items[idx_map[sel]].value;
        const char* norm = tui_theme_normalize(val);
        snprintf(app->theme, sizeof(app->theme), "%s", norm ? norm : "codex");
    } else if (app->theme_before_modal[0]) {
        snprintf(app->theme, sizeof(app->theme), "%s", app->theme_before_modal);
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
}

static void
tui_dispatch_event(tui_app_t* app, const tui_event_t* ev)
{
    if (ev->kind == EV_PASTE_START) {
        app->in_paste = true;
        app->paste_prev_cr = false;
        sb_clear(&app->paste_buf);
        return;
    }
    if (ev->kind == EV_PASTE_END) {
        app->in_paste = false;
        app->paste_prev_cr = false;
        if (app->paste_buf.data && app->paste_buf.len > 0) {
            size_t nl_cnt = 0;
            for (size_t pi = 0; pi < app->paste_buf.len; pi++) {
                if (app->paste_buf.data[pi] == '\n') {
                    nl_cnt++;
                }
            }
            if ((nl_cnt >= 3 || app->paste_buf.len >= 240) && app->pasted_count < 8) {
                char* saved = strdup(app->paste_buf.data);
                if (saved) {
                    app->pasted_chunks[app->pasted_count++] = saved;
                    char pill[64];
                    snprintf(pill,
                             sizeof(pill),
                             "[Pasted #%zu: %zu lines, %zu chars]",
                             app->pasted_count,
                             nl_cnt + 1,
                             app->paste_buf.len);
                    tui_insert_bytes(app, pill, strlen(pill));
                } else {
                    tui_insert_bytes(app, app->paste_buf.data, app->paste_buf.len);
                }
            } else {
                tui_insert_bytes(app, app->paste_buf.data, app->paste_buf.len);
            }
            sb_clear(&app->paste_buf);
        }
        return;
    }
    if (app->in_paste) {
        if (ev->kind == EV_ENTER) {
            sb_append_n(&app->paste_buf, "\n", 1);
            app->paste_prev_cr = true;
        } else if (ev->kind == EV_NEWLINE) {
            if (!app->paste_prev_cr) {
                sb_append_n(&app->paste_buf, "\n", 1);
            }
            app->paste_prev_cr = false;
        } else if (ev->kind == EV_TAB) {
            sb_append_n(&app->paste_buf, "\t", 1);
            app->paste_prev_cr = false;
        } else if (ev->kind == EV_CHAR && ev->utf8_len > 0) {
            sb_append_n(&app->paste_buf, ev->utf8, ev->utf8_len);
            app->paste_prev_cr = false;
        }
        return;
    }

    pthread_mutex_lock(&app->state_lock);
    bool ap_pending = app->approval_pending;
    bool ap_fb = app->approval_feedback_mode;
    int  ap_btn = app->approval_btn_idx;
    pthread_mutex_unlock(&app->state_lock);

    /* Approval overlay: allow scrolling transcript in both normal & feedback modes */
    if (ap_pending) {
        if (ev->kind == EV_MOUSE_LEFT_DOWN || ev->kind == EV_MOUSE_LEFT_DRAG ||
            ev->kind == EV_MOUSE_LEFT_UP) {
            tui_sel_clear(app);
            return;
        }
        int page = app->rows > 10 ? app->rows - 8 : 5;
        if (ev->kind == EV_PGUP || ev->kind == EV_CTRL_B || ev->kind == EV_ALT_V) {
            tui_scroll_by(app, page);
            return;
        }
        if (ev->kind == EV_PGDN) {
            tui_scroll_by(app, -page);
            return;
        }
        if (ev->kind == EV_MOUSE_WHEEL_UP || ev->kind == EV_ALT_UP || ev->kind == EV_SCROLL_UP_LINE) {
            tui_scroll_by(app, 3);
            return;
        }
        if (ev->kind == EV_MOUSE_WHEEL_DOWN || ev->kind == EV_ALT_DOWN || ev->kind == EV_SCROLL_DOWN_LINE) {
            tui_scroll_by(app, -3);
            return;
        }
        if (ev->kind == EV_CTRL_C) {
            tui_request_cancel_active(app, false);
            return;
        }
        if (ev->kind == EV_CTRL_L) {
            app->dirty = true;
            return;
        }

        if (ap_fb) {
            if (ev->kind == EV_ESC) {
                pthread_mutex_lock(&app->state_lock);
                app->approval_feedback_mode = false;
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            } else if (ev->kind == EV_ENTER || ev->kind == EV_NEWLINE) {
                char fb[512] = {0};
                pthread_mutex_lock(&app->state_lock);
                if (app->feedback_input.data) {
                    snprintf(fb, sizeof(fb), "%s", app->feedback_input.data);
                }
                pthread_mutex_unlock(&app->state_lock);
                tui_resolve_approval(app, AI_APPROVAL_DENY, fb);
            } else if (ev->kind == EV_BACKSPACE) {
                pthread_mutex_lock(&app->state_lock);
                if (app->feedback_input.len > 0 && app->feedback_input.data) {
                    size_t p = utf8_prev_char(app->feedback_input.data, app->feedback_input.len);
                    app->feedback_input.data[p] = '\0';
                    app->feedback_input.len = p;
                    app->dirty = true;
                }
                pthread_mutex_unlock(&app->state_lock);
            } else if (ev->kind == EV_CHAR && ev->utf8_len > 0) {
                pthread_mutex_lock(&app->state_lock);
                sb_append_n(&app->feedback_input, ev->utf8, ev->utf8_len);
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            }
            return;
        }

        if (ev->kind == EV_CHAR && ev->utf8_len == 1) {
            char ch = ev->utf8[0];
            if (ch == 'a' || ch == 'A' || ch == 'y' || ch == 'Y' || ch == '1') {
                tui_resolve_approval(app, AI_APPROVAL_ALLOW_ONCE, "");
            } else if (ch == 's' || ch == 'S' || ch == '2') {
                tui_resolve_approval(app, AI_APPROVAL_ALLOW_SESSION, "");
            } else if (ch == 'd' || ch == 'D' || ch == 'n' || ch == 'N' || ch == '3') {
                tui_resolve_approval(app, AI_APPROVAL_DENY, "Denied by user");
            } else if (ch == 'f' || ch == 'F' || ch == '4') {
                pthread_mutex_lock(&app->state_lock);
                app->approval_feedback_mode = true;
                sb_clear(&app->feedback_input);
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            } else if (ch == 'p' || ch == 'P' || ch == '5') {
                char cmd_copy[1024] = {0};
                char ws_copy[PATH_MAX] = {0};
                char pfx[128] = {0};
                pthread_mutex_lock(&app->state_lock);
                snprintf(cmd_copy, sizeof(cmd_copy), "%s", app->approval_req.command);
                snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
                pthread_mutex_unlock(&app->state_lock);
                tui_derive_exec_rule_prefix(cmd_copy, pfx, sizeof(pfx));
                if (pfx[0]) {
                    char err[256] = {0};
                    if (pico_coding_config_persist_exec_rule(
                            pfx, AI_EXEC_RULE_ALLOW, false, ws_copy, err, sizeof(err)) == 0) {
                        tui_reload_exec_policy_from_disk(app);
                        char nmsg[256];
                        snprintf(nmsg, sizeof(nmsg), "Saved persistent allow rule: %s", pfx);
                        tui_add_system_msg(app, nmsg);
                    }
                }
                tui_resolve_approval(app, AI_APPROVAL_ALLOW_SESSION, "");
            }
        } else if (ev->kind == EV_TAB || ev->kind == EV_RIGHT) {
            pthread_mutex_lock(&app->state_lock);
            app->approval_btn_idx = (ap_btn + 1) % 5;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        } else if (ev->kind == EV_LEFT) {
            pthread_mutex_lock(&app->state_lock);
            app->approval_btn_idx = (ap_btn + 4) % 5;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        } else if (ev->kind == EV_ENTER) {
            if (ap_btn == 3) {
                pthread_mutex_lock(&app->state_lock);
                app->approval_feedback_mode = true;
                sb_clear(&app->feedback_input);
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            } else if (ap_btn == 4) {
                char cmd_copy[1024] = {0};
                char ws_copy[PATH_MAX] = {0};
                char pfx[128] = {0};
                pthread_mutex_lock(&app->state_lock);
                snprintf(cmd_copy, sizeof(cmd_copy), "%s", app->approval_req.command);
                snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
                pthread_mutex_unlock(&app->state_lock);
                tui_derive_exec_rule_prefix(cmd_copy, pfx, sizeof(pfx));
                if (pfx[0]) {
                    char err[256] = {0};
                    if (pico_coding_config_persist_exec_rule(
                            pfx, AI_EXEC_RULE_ALLOW, false, ws_copy, err, sizeof(err)) == 0) {
                        tui_reload_exec_policy_from_disk(app);
                        char nmsg[256];
                        snprintf(nmsg, sizeof(nmsg), "Saved persistent allow rule: %s", pfx);
                        tui_add_system_msg(app, nmsg);
                    }
                }
                tui_resolve_approval(app, AI_APPROVAL_ALLOW_SESSION, "");
            } else {
                ai_approval_decision_t dec =
                    ap_btn == 0 ? AI_APPROVAL_ALLOW_ONCE
                                : (ap_btn == 1 ? AI_APPROVAL_ALLOW_SESSION : AI_APPROVAL_DENY);
                tui_resolve_approval(app, dec, dec == AI_APPROVAL_DENY ? "Denied by user" : "");
            }
        }
        /* EV_UP, EV_DOWN, EV_SHIFT_TAB, EV_MOUSE_OTHER, EV_UNKNOWN_SEQ safely ignored */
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
        if (ev->kind == EV_MOUSE_LEFT_DOWN || ev->kind == EV_MOUSE_LEFT_DRAG ||
            ev->kind == EV_MOUSE_LEFT_UP) {
            tui_sel_clear(app);
            return;
        }
        int page = app->rows > 10 ? app->rows - 8 : 5;
        if (ev->kind == EV_PGUP || ev->kind == EV_CTRL_B || ev->kind == EV_ALT_V) {
            tui_scroll_by(app, page);
            return;
        }
        if (ev->kind == EV_PGDN) {
            tui_scroll_by(app, -page);
            return;
        }
        if (ev->kind == EV_MOUSE_WHEEL_UP || ev->kind == EV_ALT_UP || ev->kind == EV_SCROLL_UP_LINE) {
            tui_scroll_by(app, 3);
            return;
        }
        if (ev->kind == EV_MOUSE_WHEEL_DOWN || ev->kind == EV_ALT_DOWN || ev->kind == EV_SCROLL_DOWN_LINE) {
            tui_scroll_by(app, -3);
            return;
        }
        if (ev->kind == EV_CTRL_C) {
            pthread_mutex_lock(&app->state_lock);
            app->user_input_cancelled = true;
            app->user_input_resolved = true;
            app->turn_cancel = true;
            pthread_cond_broadcast(&app->user_input_cond);
            pthread_mutex_unlock(&app->state_lock);
            return;
        }
        if (ui_custom) {
            if (ev->kind == EV_ESC) {
                pthread_mutex_lock(&app->state_lock);
                if (ui_opt_cnt > 0) {
                    app->ui_custom_mode = false;
                } else {
                    app->user_input_cancelled = true;
                    app->user_input_resolved = true;
                    pthread_cond_broadcast(&app->user_input_cond);
                }
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            } else if (ev->kind == EV_ENTER || ev->kind == EV_NEWLINE) {
                pthread_mutex_lock(&app->state_lock);
                snprintf(app->ui_answers[ui_q_idx],
                         sizeof(app->ui_answers[0]),
                         "%s",
                         app->ui_custom_input.data ? app->ui_custom_input.data : "");
                sb_clear(&app->ui_custom_input);
                if (ui_q_idx + 1 < ui_q_cnt) {
                    app->ui_q_idx++;
                    app->ui_opt_sel = 0;
                    app->ui_custom_mode = (app->ui_questions[app->ui_q_idx].opt_count == 0);
                } else {
                    app->user_input_resolved = true;
                    pthread_cond_broadcast(&app->user_input_cond);
                }
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            } else if (ev->kind == EV_BACKSPACE) {
                pthread_mutex_lock(&app->state_lock);
                if (app->ui_custom_input.len > 0 && app->ui_custom_input.data) {
                    size_t p = utf8_prev_char(app->ui_custom_input.data, app->ui_custom_input.len);
                    app->ui_custom_input.data[p] = '\0';
                    app->ui_custom_input.len = p;
                    app->dirty = true;
                }
                pthread_mutex_unlock(&app->state_lock);
            } else if (ev->kind == EV_CHAR && ev->utf8_len > 0) {
                pthread_mutex_lock(&app->state_lock);
                sb_append_n(&app->ui_custom_input, ev->utf8, ev->utf8_len);
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            }
            return;
        }
        int total_choices = ui_opt_cnt + 1;
        if (ev->kind == EV_ESC) {
            pthread_mutex_lock(&app->state_lock);
            app->user_input_cancelled = true;
            app->user_input_resolved = true;
            pthread_cond_broadcast(&app->user_input_cond);
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        } else if (ev->kind == EV_UP || ev->kind == EV_CTRL_P) {
            pthread_mutex_lock(&app->state_lock);
            app->ui_opt_sel = (ui_opt_sel + total_choices - 1) % total_choices;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        } else if (ev->kind == EV_DOWN || ev->kind == EV_CTRL_N) {
            pthread_mutex_lock(&app->state_lock);
            app->ui_opt_sel = (ui_opt_sel + 1) % total_choices;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        } else if (ev->kind == EV_CHAR && ev->utf8_len == 1 &&
                   ev->utf8[0] >= '1' && ev->utf8[0] <= '6') {
            int pick = (int)(ev->utf8[0] - '1');
            if (pick < ui_opt_cnt) {
                pthread_mutex_lock(&app->state_lock);
                char chosen[96];
                memcpy(chosen, app->ui_questions[ui_q_idx].opt_labels[pick], sizeof(chosen));
                chosen[sizeof(chosen) - 1] = '\0';
                snprintf(app->ui_answers[ui_q_idx], sizeof(app->ui_answers[0]), "%s", chosen);
                if (ui_q_idx + 1 < ui_q_cnt) {
                    app->ui_q_idx++;
                    app->ui_opt_sel = 0;
                    app->ui_custom_mode = (app->ui_questions[app->ui_q_idx].opt_count == 0);
                } else {
                    app->user_input_resolved = true;
                    pthread_cond_broadcast(&app->user_input_cond);
                }
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            }
        } else if (ev->kind == EV_ENTER) {
            pthread_mutex_lock(&app->state_lock);
            if (ui_opt_sel >= ui_opt_cnt) {
                app->ui_custom_mode = true;
                sb_clear(&app->ui_custom_input);
            } else {
                char chosen[96];
                memcpy(chosen, app->ui_questions[ui_q_idx].opt_labels[ui_opt_sel], sizeof(chosen));
                chosen[sizeof(chosen) - 1] = '\0';
                snprintf(app->ui_answers[ui_q_idx], sizeof(app->ui_answers[0]), "%s", chosen);
                if (ui_q_idx + 1 < ui_q_cnt) {
                    app->ui_q_idx++;
                    app->ui_opt_sel = 0;
                    app->ui_custom_mode = (app->ui_questions[app->ui_q_idx].opt_count == 0);
                } else {
                    app->user_input_resolved = true;
                    pthread_cond_broadcast(&app->user_input_cond);
                }
            }
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        }
        return;
    }

    /* Interactive modal pickers */
    if (app->modal_kind != MODAL_NONE) {
        if (ev->kind == EV_MOUSE_LEFT_DOWN || ev->kind == EV_MOUSE_LEFT_DRAG ||
            ev->kind == EV_MOUSE_LEFT_UP) {
            tui_sel_clear(app);
            return;
        }
        int idx_map[256];
        int fcnt = tui_modal_filtered_indices(app, idx_map, 256);
        if (ev->kind == EV_ESC || ev->kind == EV_CTRL_C) {
            if (app->modal_kind == MODAL_THEME) {
                pthread_mutex_lock(&app->state_lock);
                if (app->theme_before_modal[0]) {
                    snprintf(app->theme, sizeof(app->theme), "%s", app->theme_before_modal);
                    app->theme_before_modal[0] = '\0';
                }
                pthread_mutex_unlock(&app->state_lock);
            }
            tui_modal_close(app);
        } else if (ev->kind == EV_UP || ev->kind == EV_CTRL_P || ev->kind == EV_MOUSE_WHEEL_UP) {
            if (fcnt > 0) {
                app->modal_sel = (app->modal_sel + fcnt - 1) % fcnt;
                tui_modal_sync_theme_preview(app);
                app->dirty = true;
            }
        } else if (ev->kind == EV_DOWN || ev->kind == EV_CTRL_N || ev->kind == EV_MOUSE_WHEEL_DOWN) {
            if (fcnt > 0) {
                app->modal_sel = (app->modal_sel + 1) % fcnt;
                tui_modal_sync_theme_preview(app);
                app->dirty = true;
            }
        } else if (ev->kind == EV_PGUP) {
            if (fcnt > 0) {
                app->modal_sel -= 8;
                if (app->modal_sel < 0) {
                    app->modal_sel = 0;
                }
                tui_modal_sync_theme_preview(app);
                app->dirty = true;
            }
        } else if (ev->kind == EV_PGDN) {
            if (fcnt > 0) {
                app->modal_sel += 8;
                if (app->modal_sel >= fcnt) {
                    app->modal_sel = fcnt - 1;
                }
                tui_modal_sync_theme_preview(app);
                app->dirty = true;
            }
        } else if (ev->kind == EV_ENTER) {
            tui_modal_apply_selected(app);
        } else if (app->modal_kind == MODAL_FEATURES && ev->kind == EV_CHAR &&
                   ev->utf8_len == 1 && ev->utf8[0] == ' ') {
            if (fcnt > 0 && app->modal_sel >= 0 && app->modal_sel < fcnt) {
                const char* fv = app->modal_items[idx_map[app->modal_sel]].value;
                tui_toggle_feature_item(app, fv, app->modal_sel);
            }
        } else if (app->modal_kind == MODAL_MCP && ev->kind == EV_CHAR && ev->utf8_len == 1 &&
                   (ev->utf8[0] == ' ' || ev->utf8[0] == 'e' || ev->utf8[0] == 'E')) {
            if (fcnt > 0 && app->modal_sel >= 0 && app->modal_sel < fcnt) {
                const tui_modal_item_t sel = app->modal_items[idx_map[app->modal_sel]];
                int                    keep_sel = app->modal_sel;
                char                   err[256] = {0};
                if (coding_local_mcp_set_enabled(sel.value, !sel.active, err, sizeof(err)) == 0) {
                    char msg[192];
                    snprintf(msg,
                             sizeof(msg),
                             "MCP '%.100s' %s.",
                             sel.value,
                             !sel.active ? "enabled" : "disabled");
                    tui_add_system_msg(app, msg);
                    tui_modal_open_mcp(app);
                    if (keep_sel >= 0 && (size_t)keep_sel < app->modal_count) {
                        app->modal_sel = keep_sel;
                    }
                    app->dirty = true;
                } else {
                    tui_add_error_msg(app, err[0] ? err : "failed to toggle MCP server");
                }
            }
        } else if (app->modal_kind == MODAL_MCP && ev->kind == EV_CHAR && ev->utf8_len == 1 &&
                   (ev->utf8[0] == 't' || ev->utf8[0] == 'T')) {
            tui_modal_apply_selected(app);
        } else if (app->modal_filterable && ev->kind == EV_BACKSPACE) {
            if (app->modal_filter.len > 0 && app->modal_filter.data) {
                size_t p = utf8_prev_char(app->modal_filter.data, app->modal_filter.len);
                app->modal_filter.data[p] = '\0';
                app->modal_filter.len = p;
                app->modal_sel = 0;
                app->modal_scroll = 0;
                tui_modal_sync_theme_preview(app);
                app->dirty = true;
            }
        } else if (app->modal_filterable && ev->kind == EV_CHAR && ev->utf8_len > 0) {
            sb_append_n(&app->modal_filter, ev->utf8, ev->utf8_len);
            app->modal_sel = 0;
            app->modal_scroll = 0;
            tui_modal_sync_theme_preview(app);
            app->dirty = true;
        }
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
