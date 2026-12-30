#include "cli/tui/coding_tui_input_dispatch_priv.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

bool
coding_tui_input_dispatch_priv_paste(tui_app_t* app, const tui_event_t* ev)
{
    if (ev->kind == EV_PASTE_START) {
        app->in_paste = true;
        app->paste_prev_cr = false;
        sb_clear(&app->paste_buf);
        return true;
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
            if ((nl_cnt >= TUI_PASTE_PILL_MIN_LINES ||
                 app->paste_buf.len >= TUI_PASTE_PILL_MIN_CHARS) &&
                app->pasted_count < TUI_MAX_PASTED_CHUNKS) {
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
        return true;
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
        return true;
    }
    return false;
}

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

void
coding_tui_input_dispatch_priv_modal(tui_app_t* app, const tui_event_t* ev)
{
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
}
