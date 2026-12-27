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

static bool
is_prefix_of(const char* buf, size_t len, const char* target)
{
    size_t tlen = strlen(target);
    return len > 0 && len < tlen && memcmp(buf, target, len) == 0;
}

static bool
parse_sgr_uint(const char* buf, size_t* pos, size_t end, int max_val, int* out)
{
    size_t start = *pos;
    int    val = 0;
    size_t digits = 0;
    while (*pos < end && isdigit((unsigned char)buf[*pos])) {
        int d = buf[*pos] - '0';
        digits++;
        if (digits > 5 || val > (max_val - d) / 10) {
            return false;
        }
        val = val * 10 + d;
        (*pos)++;
    }
    if (*pos == start) {
        return false;
    }
    *out = val;
    return true;
}

size_t
tui_decode_escape_seq(const char* buf, size_t len, tui_event_t* ev, bool flush_esc)
{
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
                bool   ok = parse_sgr_uint(buf, &k, j, 9999, &btn) && k < j && buf[k] == ';';
                if (ok) {
                    k++;
                    ok = parse_sgr_uint(buf, &k, j, 65535, &mx) && k < j && buf[k] == ';';
                }
                if (ok) {
                    k++;
                    ok = parse_sgr_uint(buf, &k, j, 65535, &my) && k == j;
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

            /* DEC 1004 focus events: ESC[I = focus in, ESC[O = focus out.
             * Fed to the smart turn notification focus gate (see
             * coding_session_notify.c). */
            if ((final == 'I' || final == 'O') && slen == 0) {
                ev->kind = (final == 'I') ? EV_FOCUS_IN : EV_FOCUS_OUT;
                return j + 1;
            }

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
