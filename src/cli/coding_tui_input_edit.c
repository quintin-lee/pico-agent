#include "cli/coding_tui_priv.h"
#include "cli/coding_config.h"
#include "application/ai/config_provider.h"
#include "services/ai/coding/coding_bg_proc.h"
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

static int
utf8_expected_len(unsigned char lead)
{
    if (lead < 0x80) {
        return 1;
    }
    if ((lead & 0xE0) == 0xC0) {
        return 2;
    }
    if ((lead & 0xF0) == 0xE0) {
        return 3;
    }
    if ((lead & 0xF8) == 0xF0) {
        return 4;
    }
    return 1;
}

static bool
is_prefix_of(const char* buf, size_t len, const char* target)
{
    size_t tlen = strlen(target);
    return len > 0 && len < tlen && memcmp(buf, target, len) == 0;
}

int64_t
elapsed_ms_since(const struct timespec* since)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)(now.tv_sec - since->tv_sec) * 1000 +
           (int64_t)(now.tv_nsec - since->tv_nsec) / 1000000;
}

/* Decode one event from buf[0..len).
 * Returns bytes consumed (>0), or 0 if more bytes are needed. */
size_t
tui_decode_one_event(tui_app_t* app, const char* buf, size_t len, tui_event_t* ev, bool flush_esc)
{
    memset(ev, 0, sizeof(*ev));
    if (len == 0) {
        return 0;
    }

    /* Bracketed paste mode: only recognize \x1b[201~ as exit marker */
    if (app->in_paste) {
        static const char k_end_paste[] = "\x1b[201~";
        unsigned char     c = (unsigned char)buf[0];
        if (c == '\x1b') {
            if (len >= 6 && memcmp(buf, k_end_paste, 6) == 0) {
                ev->kind = EV_PASTE_END;
                return 6;
            }
            if (is_prefix_of(buf, len, k_end_paste) && !flush_esc) {
                return 0;
            }
            /* Not end-of-paste; consume stray escape byte */
            ev->kind = EV_UNKNOWN_SEQ;
            return 1;
        }
        if (c == '\r') {
            ev->kind = EV_NEWLINE;
            return (len >= 2 && buf[1] == '\n') ? 2 : 1;
        }
        if (c == '\n') {
            ev->kind = EV_NEWLINE;
            return 1;
        }
        if (c == '\t') {
            ev->kind = EV_CHAR;
            memcpy(ev->utf8, "    ", 4);
            ev->utf8_len = 4;
            return 1;
        }
        if (c < 0x20 || c == 0x7f) {
            ev->kind = EV_UNKNOWN_SEQ;
            return 1;
        }
        if (c < 0x80) {
            ev->kind = EV_CHAR;
            ev->utf8[0] = (char)c;
            ev->utf8_len = 1;
            return 1;
        }
        int need = utf8_expected_len(c);
        if (len < (size_t)need) {
            for (size_t k = 1; k < len; k++) {
                if (((unsigned char)buf[k] & 0xC0) != 0x80) {
                    ev->kind = EV_UNKNOWN_SEQ;
                    return 1;
                }
            }
            if (!flush_esc) {
                return 0;
            }
            ev->kind = EV_UNKNOWN_SEQ;
            return 1;
        }
        ev->kind = EV_CHAR;
        ev->utf8_len = (size_t)need <= sizeof(ev->utf8) - 1 ? (size_t)need : 1;
        memcpy(ev->utf8, buf, ev->utf8_len);
        return ev->utf8_len;
    }

    unsigned char c = (unsigned char)buf[0];

    /* Escape sequences */
    if (c == '\x1b') {
        if (len == 1) {
            if (flush_esc) {
                ev->kind = EV_ESC;
                return 1;
            }
            return 0;
        }
        if (buf[1] == '\x1b') {
            if (len == 2 && !flush_esc) {
                return 0;
            }
            if (len >= 3 && buf[2] == '[') {
                if (len < 4 && !flush_esc) {
                    return 0;
                }
                if (len >= 4 && buf[3] == 'A') {
                    ev->kind = EV_ALT_UP;
                    return 4;
                }
                if (len >= 4 && buf[3] == 'B') {
                    ev->kind = EV_ALT_DOWN;
                    return 4;
                }
            }
            ev->kind = EV_ESC;
            return 1;
        }
        if (buf[1] == '\r' || buf[1] == '\n') {
            ev->kind = EV_NEWLINE;
            return 2;
        }
        if (buf[1] == 'b' || buf[1] == 'B') {
            ev->kind = EV_WORD_LEFT;
            return 2;
        }
        if (buf[1] == 'f' || buf[1] == 'F') {
            ev->kind = EV_WORD_RIGHT;
            return 2;
        }
        if (buf[1] == 'd' || buf[1] == 'D') {
            ev->kind = EV_DELETE_WORD_RIGHT;
            return 2;
        }
        if (buf[1] == 'm' || buf[1] == 'M') {
            ev->kind = EV_ALT_M;
            return 2;
        }
        if (buf[1] == 'r' || buf[1] == 'R') {
            ev->kind = EV_ALT_R;
            return 2;
        }
        if (buf[1] == 'v' || buf[1] == 'V') {
            ev->kind = EV_ALT_V;
            return 2;
        }
        if (buf[1] == 0x7f || buf[1] == 0x08) {
            ev->kind = EV_DELETE_WORD_LEFT;
            return 2;
        }
        if (buf[1] == '[') {
            /* Check bracketed paste markers first */
            if (len >= 6 && memcmp(buf, "\x1b[200~", 6) == 0) {
                ev->kind = EV_PASTE_START;
                return 6;
            }
            if (len >= 6 && memcmp(buf, "\x1b[201~", 6) == 0) {
                ev->kind = EV_PASTE_END;
                return 6;
            }
            if (!flush_esc &&
                (is_prefix_of(buf, len, "\x1b[200~") || is_prefix_of(buf, len, "\x1b[201~"))) {
                return 0;
            }
            /* SGR mouse: \x1b[<btn;x;y(M|m) */
            if (len >= 3 && buf[2] == '<') {
                size_t j = 3;
                while (j < len && buf[j] != 'M' && buf[j] != 'm' && j < TUI_MAX_SEQ_LEN) {
                    j++;
                }
                if (j >= len && len < TUI_MAX_SEQ_LEN && !flush_esc) {
                    return 0;
                }
                if (j < len && (buf[j] == 'M' || buf[j] == 'm')) {
                    int    btn = 0, mx = 0, my = 0;
                    size_t k = 3;
                    size_t d0 = k;
                    while (k < j && isdigit((unsigned char)buf[k])) {
                        btn = btn * 10 + (buf[k] - '0');
                        k++;
                    }
                    bool ok = (k > d0 && k < j && buf[k] == ';');
                    if (ok) {
                        k++;
                        size_t d1 = k;
                        while (k < j && isdigit((unsigned char)buf[k])) {
                            mx = mx * 10 + (buf[k] - '0');
                            k++;
                        }
                        ok = (k > d1 && k < j && buf[k] == ';');
                    }
                    if (ok) {
                        k++;
                        size_t d2 = k;
                        while (k < j && isdigit((unsigned char)buf[k])) {
                            my = my * 10 + (buf[k] - '0');
                            k++;
                        }
                        ok = (k > d2 && k == j);
                    }
                    if (!ok) {
                        ev->kind = EV_UNKNOWN_SEQ;
                        return j + 1;
                    }
                    ev->mouse_btn = btn;
                    ev->mouse_col = mx;
                    ev->mouse_row = my;
                    if ((btn & 64) != 0 && (btn & 3) == 0) {
                        ev->kind = EV_MOUSE_WHEEL_UP;
                    } else if ((btn & 64) != 0 && (btn & 3) == 1) {
                        ev->kind = EV_MOUSE_WHEEL_DOWN;
                    } else if ((btn & 64) == 0) {
                        int  low = btn & 3;
                        bool is_motion = (btn & 32) != 0;
                        bool is_release = (buf[j] == 'm');
                        if (is_release && low == 0) {
                            ev->kind = EV_MOUSE_LEFT_UP;
                        } else if (!is_release && is_motion && low == 0) {
                            ev->kind = EV_MOUSE_LEFT_DRAG;
                        } else if (!is_release && !is_motion && low == 0) {
                            ev->kind = EV_MOUSE_LEFT_DOWN;
                        } else {
                            ev->kind = EV_MOUSE_OTHER;
                        }
                    } else {
                        ev->kind = EV_MOUSE_OTHER;
                    }
                    return j + 1;
                }
                ev->kind = EV_UNKNOWN_SEQ;
                return j < len ? j + 1 : len;
            }
            /* Legacy X10 mouse: \x1b[M <cb> <cx> <cy> */
            if (len >= 3 && buf[2] == 'M') {
                if (len < 6 && !flush_esc) {
                    return 0;
                }
                if (len >= 6) {
                    int cb = (unsigned char)buf[3] - 32;
                    ev->mouse_btn = cb;
                    ev->mouse_col = (unsigned char)buf[4] - 32;
                    ev->mouse_row = (unsigned char)buf[5] - 32;
                    if ((cb & 64) != 0 && (cb & 3) == 0) {
                        ev->kind = EV_MOUSE_WHEEL_UP;
                    } else if ((cb & 64) != 0 && (cb & 3) == 1) {
                        ev->kind = EV_MOUSE_WHEEL_DOWN;
                    } else if ((cb & 64) == 0) {
                        int  low = cb & 3;
                        bool is_motion = (cb & 32) != 0;
                        if (!is_motion && low == 0) {
                            ev->kind = EV_MOUSE_LEFT_DOWN;
                        } else if (is_motion && low == 0) {
                            ev->kind = EV_MOUSE_LEFT_DRAG;
                        } else if (!is_motion && low == 3) {
                            ev->kind = EV_MOUSE_LEFT_UP;
                        } else {
                            ev->kind = EV_MOUSE_OTHER;
                        }
                    } else {
                        ev->kind = EV_MOUSE_OTHER;
                    }
                    return 6;
                }
                ev->kind = EV_UNKNOWN_SEQ;
                return len;
            }
            /* General CSI sequence: \x1b[ params final(0x40..0x7e) */
            size_t j = 2;
            while (j < len && ((unsigned char)buf[j] < 0x40 || (unsigned char)buf[j] > 0x7e) &&
                   j < TUI_MAX_SEQ_LEN) {
                j++;
            }
            if (j >= len && len < TUI_MAX_SEQ_LEN && !flush_esc) {
                return 0;
            }
            if (j < len && (unsigned char)buf[j] >= 0x40 && (unsigned char)buf[j] <= 0x7e) {
                char   seq[32];
                size_t slen = j - 2;
                if (slen >= sizeof(seq)) {
                    slen = sizeof(seq) - 1;
                }
                memcpy(seq, buf + 2, slen);
                seq[slen] = '\0';
                char final = buf[j];

                if (final == 'Z' && slen == 0) {
                    ev->kind = EV_SHIFT_TAB;
                } else if ((final == 'u' && strcmp(seq, "13;2") == 0) ||
                           (final == '~' && strcmp(seq, "27;2;13") == 0)) {
                    ev->kind = EV_NEWLINE;
                } else if (final == 'A' && slen == 0) {
                    ev->kind = EV_UP;
                } else if (final == 'B' && slen == 0) {
                    ev->kind = EV_DOWN;
                } else if (final == 'C' && slen == 0) {
                    ev->kind = EV_RIGHT;
                } else if (final == 'D' && slen == 0) {
                    ev->kind = EV_LEFT;
                } else if (final == 'C' && (strstr(seq, ";5") != NULL || strstr(seq, ";3") != NULL)) {
                    ev->kind = EV_WORD_RIGHT;
                } else if (final == 'D' && (strstr(seq, ";5") != NULL || strstr(seq, ";3") != NULL)) {
                    ev->kind = EV_WORD_LEFT;
                } else if (final == 'A' && strstr(seq, ";3") != NULL) {
                    ev->kind = EV_ALT_UP;
                } else if (final == 'B' && strstr(seq, ";3") != NULL) {
                    ev->kind = EV_ALT_DOWN;
                } else if (final == 'A' && (strstr(seq, ";2") != NULL || strstr(seq, ";5") != NULL)) {
                    ev->kind = EV_SCROLL_UP_LINE;
                } else if (final == 'B' && (strstr(seq, ";2") != NULL || strstr(seq, ";5") != NULL)) {
                    ev->kind = EV_SCROLL_DOWN_LINE;
                } else if (final == 'H') {
                    ev->kind = EV_HOME;
                } else if (final == 'F') {
                    ev->kind = EV_END;
                } else if (final == '~') {
                    int num = atoi(seq);
                    if (num == 3) {
                        ev->kind = EV_DELETE;
                    } else if (num == 5) {
                        ev->kind = EV_PGUP;
                    } else if (num == 6) {
                        ev->kind = EV_PGDN;
                    } else if (num == 1 || num == 7) {
                        ev->kind = EV_HOME;
                    } else if (num == 4 || num == 8) {
                        ev->kind = EV_END;
                    } else {
                        ev->kind = EV_UNKNOWN_SEQ;
                    }
                } else {
                    ev->kind = EV_UNKNOWN_SEQ;
                }
                return j + 1;
            }
            ev->kind = EV_UNKNOWN_SEQ;
            return j < len ? j + 1 : len;
        }
        if (buf[1] == 'O') {
            if (len < 3) {
                return flush_esc ? len : 0;
            }
            if (buf[2] == 'H') {
                ev->kind = EV_HOME;
            } else if (buf[2] == 'F') {
                ev->kind = EV_END;
            } else if (buf[2] == 'A') {
                ev->kind = EV_UP;
            } else if (buf[2] == 'B') {
                ev->kind = EV_DOWN;
            } else if (buf[2] == 'C') {
                ev->kind = EV_RIGHT;
            } else if (buf[2] == 'D') {
                ev->kind = EV_LEFT;
            } else {
                ev->kind = EV_UNKNOWN_SEQ;
            }
            return 3;
        }
        ev->kind = EV_UNKNOWN_SEQ;
        return 2;
    }

    if (c == '\n') {
        ev->kind = EV_NEWLINE;
        return 1;
    }
    if (c == '\r') {
        ev->kind = EV_ENTER;
        return 1;
    }
    if (c == '\t') {
        ev->kind = EV_TAB;
        return 1;
    }
    if (c == 0x7f || c == 0x08) {
        ev->kind = EV_BACKSPACE;
        return 1;
    }
    if (c == 0x01) {
        ev->kind = EV_CTRL_A;
        return 1;
    }
    if (c == 0x02) {
        ev->kind = EV_CTRL_B;
        return 1;
    }
    if (c == 0x03) {
        ev->kind = EV_CTRL_C;
        return 1;
    }
    if (c == 0x04) {
        ev->kind = EV_CTRL_D;
        return 1;
    }
    if (c == 0x05) {
        ev->kind = EV_CTRL_E;
        return 1;
    }
    if (c == 0x06) {
        ev->kind = EV_CTRL_F;
        return 1;
    }
    if (c == 0x07) {
        ev->kind = EV_CTRL_G;
        return 1;
    }
    if (c == 0x0b) {
        ev->kind = EV_CTRL_K;
        return 1;
    }
    if (c == 0x0c) {
        ev->kind = EV_CTRL_L;
        return 1;
    }
    if (c == 0x0e) {
        ev->kind = EV_CTRL_N;
        return 1;
    }
    if (c == 0x0f) {
        ev->kind = EV_CTRL_O;
        return 1;
    }
    if (c == 0x10) {
        ev->kind = EV_CTRL_P;
        return 1;
    }
    if (c == 0x12) {
        ev->kind = EV_CTRL_R;
        return 1;
    }
    if (c == 0x14) {
        ev->kind = EV_CTRL_T;
        return 1;
    }
    if (c == 0x15) {
        ev->kind = EV_CTRL_U;
        return 1;
    }
    if (c == 0x17) {
        ev->kind = EV_CTRL_W;
        return 1;
    }
    if (c == 0x1a) {
        ev->kind = EV_CTRL_Z;
        return 1;
    }
    if (c < 0x20) {
        ev->kind = EV_UNKNOWN_SEQ;
        return 1;
    }
    if (c < 0x80) {
        ev->kind = EV_CHAR;
        ev->utf8[0] = (char)c;
        ev->utf8_len = 1;
        return 1;
    }

    /* Multi-byte UTF-8 */
    int need = utf8_expected_len(c);
    if (len < (size_t)need) {
        for (size_t k = 1; k < len; k++) {
            if (((unsigned char)buf[k] & 0xC0) != 0x80) {
                ev->kind = EV_UNKNOWN_SEQ;
                return 1;
            }
        }
        if (!flush_esc) {
            return 0;
        }
        ev->kind = EV_UNKNOWN_SEQ;
        return 1;
    }
    for (int k = 1; k < need; k++) {
        if (((unsigned char)buf[k] & 0xC0) != 0x80) {
            ev->kind = EV_UNKNOWN_SEQ;
            return 1;
        }
    }
    ev->kind = EV_CHAR;
    ev->utf8_len = (size_t)need;
    memcpy(ev->utf8, buf, ev->utf8_len);
    return ev->utf8_len;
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
