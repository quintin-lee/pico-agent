#include "cli/tui/coding_tui_input_dispatch_priv.h"
#include "cli/config/coding_config.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

void
coding_tui_input_dispatch_priv_approval(tui_app_t*         app,
                                        const tui_event_t* ev,
                                        bool               ap_fb,
                                        int                ap_btn)
{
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
}

void
coding_tui_input_dispatch_priv_user_input(tui_app_t*         app,
                                          const tui_event_t* ev,
                                          bool               ui_custom,
                                          int                ui_q_idx,
                                          int                ui_q_cnt,
                                          int                ui_opt_sel,
                                          int                ui_opt_cnt)
{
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
}
