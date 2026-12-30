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
        return tui_decode_escape_seq(buf, len, ev, flush_esc);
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
    if (c == 0x16) {
        /* Ctrl+V: bracketed-paste channels carry text only; image pastes come
         * from the system clipboard via the async worker (coding_tui_clipboard_image.c).
         * Terminals that support image-in-clipboard signal it out-of-band. */
        ev->kind = EV_CTRL_V;
        return 1;
    }
    if (c == 0x17) {
        ev->kind = EV_CTRL_W;
        return 1;
    }
    if (c == 0x19) {
        ev->kind = EV_CTRL_Y;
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
