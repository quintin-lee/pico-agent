#include "cli/session/coding_session_priv.h"

#include "application/ai/config_provider.h"
#include "common/db.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/model/provider.h"
#include "services/ai/runtime/loop.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PICO_OSC52_MAX_BYTES     65536

/* -------------------------------------------------------------------------- */
/* Formatting, git summary, export, OSC52, model/provider checks              */
/* -------------------------------------------------------------------------- */

void
pico_cli_git_summary(const char* workspace_root,
                     char*       branch_out,
                     size_t      branch_cap,
                     int*        dirty_count_out)
{
    if (branch_out && branch_cap > 0) {
        branch_out[0] = '\0';
    }
    if (dirty_count_out) {
        *dirty_count_out = 0;
    }
    if (!workspace_root || !workspace_root[0]) {
        return;
    }
    char* br = NULL;
    char* st = NULL;
    coding_get_git_diff(workspace_root, &br, &st, NULL);
    if (branch_out && branch_cap > 0 && br) {
        snprintf(branch_out, branch_cap, "%s", br);
    }
    if (dirty_count_out && st && st[0]) {
        int         dirty = 0;
        const char* p = st;
        while (*p) {
            const char* nl = strchr(p, '\n');
            size_t      len = nl ? (size_t)(nl - p) : strlen(p);
            if (len > 0) {
                dirty++;
            }
            if (!nl) {
                break;
            }
            p = nl + 1;
        }
        *dirty_count_out = dirty;
    }
    free(br);
    free(st);
}

void
pico_cli_git_head_short(const char* workspace_root, char* out_sha, size_t cap)
{
    if (out_sha && cap > 0) {
        out_sha[0] = '\0';
    }
    if (!workspace_root || !workspace_root[0] || !out_sha || cap < 2) {
        return;
    }
    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) {
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        char* const argv[] = {(char*)"git",
                              (char*)"-C",
                              (char*)workspace_root,
                              (char*)"rev-parse",
                              (char*)"--short=12",
                              (char*)"HEAD",
                              NULL};
        execvp("git", argv);
        _exit(127);
    }
    close(pfd[1]);
    if (pid > 0) {
        char    buf[64] = {0};
        ssize_t n = read(pfd[0], buf, sizeof(buf) - 1);
        close(pfd[0]);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        }
        if (n > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                             buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
                buf[--n] = '\0';
            }
            snprintf(out_sha, cap, "%s", buf);
        }
    } else {
        close(pfd[0]);
    }
}

static size_t
pico_utf8_cp_len(const char* s, size_t rem)
{
    if (rem == 0) {
        return 0;
    }
    unsigned char c = (unsigned char)s[0];
    if ((c & 0x80) == 0x00) {
        return 1;
    }
    if ((c & 0xE0) == 0xC0 && rem >= 2 &&
        ((unsigned char)s[1] & 0xC0) == 0x80) {
        return 2;
    }
    if ((c & 0xF0) == 0xE0 && rem >= 3 &&
        ((unsigned char)s[1] & 0xC0) == 0x80 &&
        ((unsigned char)s[2] & 0xC0) == 0x80) {
        return 3;
    }
    if ((c & 0xF8) == 0xF0 && rem >= 4 &&
        ((unsigned char)s[1] & 0xC0) == 0x80 &&
        ((unsigned char)s[2] & 0xC0) == 0x80 &&
        ((unsigned char)s[3] & 0xC0) == 0x80) {
        return 4;
    }
    return 1;
}

void
pico_fmt_single_line_ellipsis(const char* src, char* out, size_t cap, size_t max_chars)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!src || !src[0]) {
        return;
    }

    size_t len = strlen(src);
    size_t i = 0;
    size_t o = 0;
    size_t chars = 0;
    size_t last_space_o = 0;
    size_t last_space_chars = 0;
    bool   in_space = true;
    bool   truncated = false;

    while (i < len) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!in_space) {
                if (chars >= max_chars || o + 1 >= cap) {
                    size_t k = i;
                    while (k < len && ((unsigned char)src[k] == '\r' || (unsigned char)src[k] == '\n' ||
                                       (unsigned char)src[k] == '\t' || (unsigned char)src[k] == ' ')) {
                        k++;
                    }
                    if (k < len) {
                        truncated = true;
                    }
                    break;
                }
                last_space_o = o;
                last_space_chars = chars;
                out[o++] = ' ';
                chars++;
                in_space = true;
            }
            i++;
            continue;
        }
        if (c < 0x20 || c == 0x7f) {
            i++;
            continue;
        }
        size_t cplen = pico_utf8_cp_len(src + i, len - i);
        if (chars >= max_chars || o + cplen >= cap) {
            truncated = true;
            break;
        }
        memcpy(out + o, src + i, cplen);
        o += cplen;
        chars++;
        in_space = false;
        i += cplen;
    }

    while (o > 0 && out[o - 1] == ' ') {
        o--;
        if (chars > 0) {
            chars--;
        }
    }

    if (truncated) {
        if (last_space_chars > max_chars / 2 && last_space_chars + 16 >= max_chars &&
            last_space_o > 0 && last_space_o < o) {
            o = last_space_o;
            while (o > 0 && out[o - 1] == ' ') {
                o--;
            }
        }
        const char ell[3] = {(char)0xE2, (char)0x80, (char)0xA6}; /* … */
        if (cap > 3) {
            while (o + 3 >= cap && o > 0) {
                o--;
                while (o > 0 && ((unsigned char)out[o] & 0xC0) == 0x80) {
                    o--;
                }
            }
            if (o + 3 < cap) {
                memcpy(out + o, ell, 3);
                o += 3;
            }
        }
    }
    out[o] = '\0';
}

