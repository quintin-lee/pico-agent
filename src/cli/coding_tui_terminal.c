#include "cli/coding_tui_priv.h"

#include <signal.h>
#include <unistd.h>

struct termios        g_orig_termios;
volatile sig_atomic_t g_term_raw_active = 0;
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
    const char* seq = "\x1b[?2026l\x1b[?2004l\x1b[?1006l\x1b[?1000l\x1b[?1007h\x1b[?25h\x1b[?1049l";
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
