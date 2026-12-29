#include "services/ai/coding/sandbox/coding_sandbox_exec_shell_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* GNU coreutils `env -S` re-splits its single argument like a shell would,
 * so `env -S 'rm /tmp/x'` really runs `rm`. The re-split payload must be
 * unwrapped as the command itself, never treated as the command name.
 * Extracted from coding_sandbox_exec_shell.c to keep that translation unit
 * within the 500-line budget (AGENTS.md §3). */

bool
th_env_s_payload_to_command(const char* payload, char* out, size_t cap)
{
    char   tmp[2048];
    size_t tpos = 0;
    char   quote = 0;
    bool   prev_space = false;
    for (const char* q = payload; *q && tpos + 1 < sizeof(tmp); q++) {
        if (quote) {
            if (*q == '\\' && quote == '"' && q[1]) {
                tmp[tpos++] = *q++;
                if (tpos + 1 < sizeof(tmp)) tmp[tpos++] = *q;
                prev_space = false;
                continue;
            }
            if (*q == quote) {
                quote = 0;
                tmp[tpos++] = *q;
                prev_space = false;
                continue;
            }
            tmp[tpos++] = *q;
            prev_space = false;
            continue;
        }
        if (*q == '\\' && q[1]) {
            tmp[tpos++] = *++q;
            prev_space = false;
            continue;
        }
        if (*q == '\'' || *q == '"') {
            quote = *q;
            tmp[tpos++] = *q;
            prev_space = false;
            continue;
        }
        if (isspace((unsigned char)*q)) {
            if (!prev_space && tpos + 1 < sizeof(tmp)) {
                tmp[tpos++] = ' ';
                prev_space = true;
            }
            continue;
        }
        tmp[tpos++] = *q;
        prev_space = false;
    }
    while (tpos > 0 && tmp[tpos - 1] == ' ') tpos--;
    tmp[tpos] = '\0';
    if (!tmp[0]) return false;
    if (snprintf(out, cap, "%s", tmp) >= (int)cap) return false;
    return true;
}