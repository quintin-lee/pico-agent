#include "cli/tui/coding_tui_input_dispatch_priv.h"
#include "cli/session/coding_session_notify.h"

#include <string.h>
#include <time.h>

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
