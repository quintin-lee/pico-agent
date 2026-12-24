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

void
tui_insert_bytes(tui_app_t* app, const char* bytes, size_t n)
{
    if (n == 0) {
        return;
    }
    sb_reserve(&app->input, n);
    if (app->input.len + n + 1 > app->input.cap) {
        return;
    }
    if (app->cursor < app->input.len) {
        memmove(app->input.data + app->cursor + n,
                app->input.data + app->cursor,
                app->input.len - app->cursor);
    }
    memcpy(app->input.data + app->cursor, bytes, n);
    app->input.len += n;
    app->cursor += n;
    app->input.data[app->input.len] = '\0';
    app->ctrl_c_warned = false;
    app->popup_dismissed = false;
    app->dirty = true;
}

void
tui_delete_prev_char(tui_app_t* app)
{
    if (app->cursor == 0 || !app->input.data) {
        return;
    }
    size_t prev = utf8_prev_char(app->input.data, app->cursor);
    memmove(app->input.data + prev, app->input.data + app->cursor, app->input.len - app->cursor + 1);
    app->input.len -= (app->cursor - prev);
    app->cursor = prev;
    app->popup_dismissed = false;
    app->dirty = true;
}

void
tui_delete_curr_char(tui_app_t* app)
{
    if (!app->input.data || app->cursor >= app->input.len) {
        return;
    }
    size_t next = utf8_next_char(app->input.data, app->input.len, app->cursor, NULL);
    memmove(app->input.data + app->cursor, app->input.data + next, app->input.len - next + 1);
    app->input.len -= (next - app->cursor);
    app->dirty = true;
}

void
tui_resolve_approval(tui_app_t* app, ai_approval_decision_t dec, const char* feedback)
{
    pthread_mutex_lock(&app->state_lock);
    if (app->approval_pending) {
        app->approval_decision = dec;
        snprintf(app->approval_feedback,
                 sizeof(app->approval_feedback),
                 "%s",
                 feedback ? feedback : "");
        app->approval_resolved = true;
        app->approval_feedback_mode = false;
        pthread_cond_broadcast(&app->approval_cond);
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
}

void
tui_scroll_by(tui_app_t* app, int delta)
{
    pthread_mutex_lock(&app->state_lock);
    app->scroll_offset += delta;
    if (app->scroll_offset < 0) {
        app->scroll_offset = 0;
    }
    if (app->scroll_offset > app->last_max_scroll) {
        app->scroll_offset = app->last_max_scroll;
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
}

void
tui_history_move(tui_app_t* app, int dir)
{
    if (app->hist_count == 0) {
        return;
    }
    if (dir < 0) {
        if (app->hist_pos == -1) {
            sb_clear(&app->hist_draft);
            if (app->input.data) {
                sb_append(&app->hist_draft, app->input.data);
            }
            app->hist_pos = app->hist_count - 1;
        } else if (app->hist_pos > 0) {
            app->hist_pos--;
        }
        sb_clear(&app->input);
        sb_append(&app->input, app->input_hist[app->hist_pos]);
        app->cursor = app->input.len;
    } else {
        if (app->hist_pos == -1) {
            return;
        }
        if (app->hist_pos + 1 < app->hist_count) {
            app->hist_pos++;
            sb_clear(&app->input);
            sb_append(&app->input, app->input_hist[app->hist_pos]);
        } else {
            app->hist_pos = -1;
            sb_clear(&app->input);
            if (app->hist_draft.data) {
                sb_append(&app->input, app->hist_draft.data);
            }
        }
        app->cursor = app->input.len;
    }
    app->popup_dismissed = false;
    app->dirty = true;
}

bool
tui_move_cursor_vertical(tui_app_t* app, int dir)
{
    if (!app->input.data || memchr(app->input.data, '\n', app->input.len) == NULL) {
        return false;
    }
    const char* s = app->input.data;
    size_t      len = app->input.len;
    size_t      cur = app->cursor <= len ? app->cursor : len;

    size_t lstart = cur;
    while (lstart > 0 && s[lstart - 1] != '\n') {
        lstart--;
    }
    int target_col = utf8_display_width(s + lstart, cur - lstart);

    size_t tgt_start = 0;
    size_t tgt_end = 0;
    if (dir < 0) {
        if (lstart == 0) {
            return false;
        }
        tgt_end = lstart - 1;
        tgt_start = tgt_end;
        while (tgt_start > 0 && s[tgt_start - 1] != '\n') {
            tgt_start--;
        }
    } else {
        const char* nl = strchr(s + cur, '\n');
        if (!nl) {
            return false;
        }
        tgt_start = (size_t)(nl - s) + 1;
        const char* next_nl = strchr(s + tgt_start, '\n');
        tgt_end = next_nl ? (size_t)(next_nl - s) : len;
    }

    size_t pos = tgt_start;
    int    col = 0;
    while (pos < tgt_end) {
        int    cw = 0;
        size_t next = utf8_next_char(s, tgt_end, pos, &cw);
        if (next <= pos || col + cw > target_col) {
            break;
        }
        col += cw;
        pos = next;
    }
    app->cursor = pos;
    app->dirty = true;
    return true;
}

void
tui_accept_popup(tui_app_t* app)
{
    int          indices[TUI_MAX_POPUP_ITEMS];
    int          cnt = 0;
    popup_kind_t pk = tui_update_popup(app, indices, &cnt);
    if (pk == POPUP_SLASH && cnt > 0) {
        int sel = (app->popup_sel >= 0 && app->popup_sel < cnt) ? app->popup_sel : 0;
        sb_clear(&app->input);
        sb_append(&app->input, k_slash_cmds[indices[sel]].cmd);
        app->cursor = app->input.len;
        app->dirty = true;
    } else if (pk == POPUP_AT_FILE && cnt > 0) {
        size_t tok_start = 0;
        size_t tok_end = 0;
        if (tui_detect_at_token(app, &tok_start, &tok_end, NULL, 0)) {
            int         sel = (app->popup_sel >= 0 && app->popup_sel < cnt) ? app->popup_sel : 0;
            const char* rel = app->at_cache_items[sel];
            sbuf_t      next = {0};
            sb_append_n(&next, app->input.data, tok_start);
            sb_append(&next, "@");
            sb_append(&next, rel);
            sb_append(&next, " ");
            size_t new_cur = next.len;
            if (tok_end < app->input.len) {
                sb_append_n(&next, app->input.data + tok_end, app->input.len - tok_end);
            }
            sb_free(&app->input);
            app->input = next;
            app->cursor = new_cur;
            app->popup_sel = 0;
            app->dirty = true;
        }
    } else if (pk == POPUP_SKILL && cnt > 0) {
        size_t tok_start = 0;
        size_t tok_end = 0;
        if (tui_detect_dollar_token(app, &tok_start, &tok_end, NULL, 0)) {
            int         sel = (app->popup_sel >= 0 && app->popup_sel < cnt) ? app->popup_sel : 0;
            const char* name = app->skill_cache_names[sel];
            sbuf_t      next = {0};
            sb_append_n(&next, app->input.data, tok_start);
            sb_append(&next, "$");
            sb_append(&next, name);
            sb_append(&next, " ");
            size_t new_cur = next.len;
            if (tok_end < app->input.len) {
                sb_append_n(&next, app->input.data + tok_end, app->input.len - tok_end);
            }
            sb_free(&app->input);
            app->input = next;
            app->cursor = new_cur;
            app->popup_sel = 0;
            app->dirty = true;
        }
    } else if (pk == POPUP_PROMPT && cnt > 0) {
        int         sel = (app->popup_sel >= 0 && app->popup_sel < cnt) ? app->popup_sel : 0;
        const char* name = app->skill_cache_names[sel];
        sb_clear(&app->input);
        sb_printf(&app->input, "/prompts:%s ", name);
        app->cursor = app->input.len;
        app->popup_sel = 0;
        app->dirty = true;
    }
}

static bool
is_word_sep(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '/' || c == '.' ||
           c == '-' || c == '_' || c == ':' || c == ',' || c == ';';
}

void
tui_move_word_left(tui_app_t* app)
{
    if (!app->input.data || app->cursor == 0) {
        return;
    }
    size_t p = app->cursor;
    while (p > 0 && is_word_sep((unsigned char)app->input.data[p - 1])) {
        p = utf8_prev_char(app->input.data, p);
    }
    while (p > 0 && !is_word_sep((unsigned char)app->input.data[p - 1])) {
        p = utf8_prev_char(app->input.data, p);
    }
    app->cursor = p;
    app->dirty = true;
}

void
tui_move_word_right(tui_app_t* app)
{
    if (!app->input.data || app->cursor >= app->input.len) {
        return;
    }
    size_t p = app->cursor;
    while (p < app->input.len && is_word_sep((unsigned char)app->input.data[p])) {
        p = utf8_next_char(app->input.data, app->input.len, p, NULL);
    }
    while (p < app->input.len && !is_word_sep((unsigned char)app->input.data[p])) {
        p = utf8_next_char(app->input.data, app->input.len, p, NULL);
    }
    app->cursor = p;
    app->dirty = true;
}

void
tui_delete_next_word(tui_app_t* app)
{
    if (!app->input.data || app->cursor >= app->input.len) {
        return;
    }
    size_t p = app->cursor;
    while (p < app->input.len && is_word_sep((unsigned char)app->input.data[p])) {
        p = utf8_next_char(app->input.data, app->input.len, p, NULL);
    }
    while (p < app->input.len && !is_word_sep((unsigned char)app->input.data[p])) {
        p = utf8_next_char(app->input.data, app->input.len, p, NULL);
    }
    memmove(app->input.data + app->cursor,
            app->input.data + p,
            app->input.len - p + 1);
    app->input.len -= (p - app->cursor);
    app->dirty = true;
}

void
tui_open_external_editor(tui_app_t* app)
{
    if (tui_is_running(app)) {
        tui_add_system_msg(app, "Wait for active task to finish before opening editor.");
        return;
    }
    const char* editor = getenv("VISUAL");
    if (!editor || !editor[0]) {
        editor = getenv("EDITOR");
    }
    if (!editor || !editor[0]) {
        editor = "vi";
    }

    char tmp_path[] = "/tmp/pico-compose-XXXXXX";
    int  fd = mkstemp(tmp_path);
    if (fd < 0) {
        tui_add_error_msg(app, "Failed to create temporary file for editor.");
        return;
    }
    if (app->input.data && app->input.len > 0) {
        size_t off = 0;
        while (off < app->input.len) {
            ssize_t w = write(fd, app->input.data + off, app->input.len - off);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) {
                    continue;
                }
                break;
            }
            off += (size_t)w;
        }
    }
    close(fd);

    tui_restore_terminal();

    char cmd[PATH_MAX * 2 + 512];
    char esc_path[PATH_MAX * 2];
    if (tui_shell_escape_single_quoted(tmp_path, esc_path, sizeof(esc_path))) {
        snprintf(cmd, sizeof(cmd), "%s %s", editor, esc_path);
        pid_t pid = fork();
        if (pid == 0) {
            execl("/bin/sh", "sh", "-c", cmd, (char*)NULL);
            _exit(127);
        }
        if (pid > 0) {
            int st = 0;
            while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
            }
        }
    }

    tui_enter_raw_screen(app->mouse_scroll_enabled, !app->no_alt_screen);
    tui_update_winsize(app);

    FILE* fp = fopen(tmp_path, "rb");
    if (fp) {
        char   rbuf[65536];
        size_t n = fread(rbuf, 1, sizeof(rbuf) - 1, fp);
        fclose(fp);
        while (n > 0 && (rbuf[n - 1] == '\n' || rbuf[n - 1] == '\r')) {
            n--;
        }
        rbuf[n] = '\0';
        sb_clear(&app->input);
        if (n > 0) {
            sb_append_n(&app->input, rbuf, n);
        }
        app->cursor = app->input.len;
        app->popup_dismissed = false;
    }
    unlink(tmp_path);
    app->dirty = true;
}

void
tui_suspend_to_shell(tui_app_t* app)
{
    if (tui_is_running(app)) {
        tui_add_system_msg(app, "Wait for active task to finish before suspending (Ctrl+Z).");
        return;
    }
    tui_restore_terminal();
    raise(SIGSTOP);
    g_cont_flag = 0;
    tui_enter_raw_screen(app->mouse_scroll_enabled, !app->no_alt_screen);
    tui_update_winsize(app);
    app->dirty = true;
}
