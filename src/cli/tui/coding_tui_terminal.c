#include "cli/tui/coding_tui_priv.h"

#include <signal.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct termios        g_orig_termios;
volatile sig_atomic_t g_term_raw_active = 0;
static volatile sig_atomic_t g_term_alt_screen = 1;
volatile sig_atomic_t g_resize_flag = 0;
volatile sig_atomic_t g_cont_flag = 0;
volatile sig_atomic_t g_fatal_sig = 0;
int                   g_wake_write_fd = -1;
int                   g_orig_stderr_fd = -1;

void
tui_wake_from_signal(void)
{
    int fd = g_wake_write_fd;
    if (fd >= 0) {
        char    b = 'w';
        ssize_t r = write(fd, &b, 1);
        (void)r;
    }
}

void
tui_restore_terminal(void)
{
    if (!g_term_raw_active) {
        return;
    }
    g_term_raw_active = 0;
    const char* seq = g_term_alt_screen
                          ? "\x1b[?2026l\x1b[?2004l\x1b[?1004l\x1b[?1006l\x1b[?1002l\x1b[?1000l\x1b[?1007h\x1b[?25h\x1b[?1049l"
                          : "\x1b[?2026l\x1b[?2004l\x1b[?1004l\x1b[?1006l\x1b[?1002l\x1b[?1000l\r\n\x1b[?25h";
    ssize_t     r = write(STDOUT_FILENO, seq, strlen(seq));
    (void)r;
    if (g_orig_stderr_fd >= 0) {
        (void)dup2(g_orig_stderr_fd, STDERR_FILENO);
        close(g_orig_stderr_fd);
        g_orig_stderr_fd = -1;
    }
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig_termios);
}

void
tui_sigwinch_handler(int sig)
{
    (void)sig;
    g_resize_flag = 1;
    tui_wake_from_signal();
}

void
tui_sigcont_handler(int sig)
{
    (void)sig;
    g_cont_flag = 1;
    tui_wake_from_signal();
}

void
tui_fatal_sig_handler(int sig)
{
    g_fatal_sig = sig;
    tui_wake_from_signal();
}

void
tui_apply_mouse_scroll_seq(bool enabled)
{
    const char* seq = enabled ? "\x1b[?1007l\x1b[?1000h\x1b[?1002h\x1b[?1006h"
                              : "\x1b[?1000l\x1b[?1002l\x1b[?1006l\x1b[?1007h";
    ssize_t     r = write(STDOUT_FILENO, seq, strlen(seq));
    (void)r;
}

void
tui_enter_raw_screen(bool enable_mouse_scroll, bool use_alt_screen)
{
    struct termios raw = g_orig_termios;
    raw.c_iflag &= ~(unsigned long)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    raw.c_oflag &= ~(unsigned long)OPOST;
    raw.c_lflag &= ~(unsigned long)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    raw.c_cflag &= ~(unsigned long)(CSIZE | PARENB);
    raw.c_cflag |= CS8;
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;

    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == 0) {
        g_term_raw_active = 1;
        int saved_err = dup(STDERR_FILENO);
        if (saved_err >= 0) {
            int ffl = fcntl(saved_err, F_GETFD, 0);
            if (ffl >= 0) {
                (void)fcntl(saved_err, F_SETFD, ffl | FD_CLOEXEC);
            }
            int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
            if (devnull >= 0) {
                if (dup2(devnull, STDERR_FILENO) >= 0) {
                    g_orig_stderr_fd = saved_err;
                } else {
                    close(saved_err);
                }
                close(devnull);
            } else {
                close(saved_err);
            }
        }
        g_term_alt_screen = use_alt_screen ? 1 : 0;
        const char* enter = NULL;
        /* DEC 1004 focus reporting (?1004h) feeds the smart turn-notification
         * focus gate; disabled on exit via ?1004l in tui_restore_terminal. */
        if (use_alt_screen) {
            enter = enable_mouse_scroll
                        ? "\x1b[?1049h\x1b[?1007l\x1b[?1000h\x1b[?1002h\x1b[?1006h\x1b[?2004h\x1b[?1004h"
                        : "\x1b[?1049h\x1b[?2004h\x1b[?1007h\x1b[?1004h";
        } else {
            enter = enable_mouse_scroll
                        ? "\x1b[?1000h\x1b[?1002h\x1b[?1006h\x1b[?2004h\x1b[?1004h"
                        : "\x1b[?2004h\x1b[?1004h";
        }
        ssize_t     r = write(STDOUT_FILENO, enter, strlen(enter));
        (void)r;
    }
}

/* Terminal-size fallback when TIOCGWINSZ fails (detached tty, CI PTYs). */
#define TUI_DEFAULT_COLS 80
#define TUI_DEFAULT_ROWS 24

void
tui_update_winsize(tui_app_t* app)
{
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
        app->rows = ws.ws_row;
        app->cols = ws.ws_col;
    } else {
        app->rows = TUI_DEFAULT_ROWS;
        app->cols = TUI_DEFAULT_COLS;
    }
    /* Update geometry and selection state under one lock acquisition:
     * tui_sel_clear() takes state_lock itself, so calling it unlocked here
     * would race the mouse handlers' locked reads of sel_*. */
    pthread_mutex_lock(&app->state_lock);
    tui_sel_clear_locked(app);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
}
