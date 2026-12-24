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
/* Export & OSC52 clipboard helpers                                           */
/* -------------------------------------------------------------------------- */

int
pico_cli_export_markdown(const char*         out_path,
                         const char*         workspace_root,
                         const char*         model,
                         const csilk_json_t* history)
{
    if (!out_path || !out_path[0]) {
        return -1;
    }
    pico_cs_buf_t sb = {0};
    pico_cs_buf_append(&sb, "# pico-agent Session\n\n");
    if (workspace_root && workspace_root[0]) {
        pico_cs_buf_append(&sb, "- Workspace: `");
        pico_cs_buf_append(&sb, workspace_root);
        pico_cs_buf_append(&sb, "`\n");
    }
    if (model && model[0]) {
        pico_cs_buf_append(&sb, "- Model: `");
        pico_cs_buf_append(&sb, model);
        pico_cs_buf_append(&sb, "`\n");
    }
    pico_cs_buf_append(&sb, "\n---\n\n");

    if (history && csilk_json_is_array(history)) {
        size_t n = csilk_json_array_size(history);
        for (size_t i = 0; i < n; i++) {
            csilk_json_t* m = csilk_json_array_get(history, i);
            const char*   role = m ? csilk_json_get_string(m, "role") : NULL;
            const char*   content = m ? csilk_json_get_string(m, "content") : NULL;
            if (!role) {
                continue;
            }
            if (strcmp(role, "user") == 0) {
                pico_cs_buf_append(&sb, "## User\n\n");
            } else if (strcmp(role, "assistant") == 0) {
                pico_cs_buf_append(&sb, "## Assistant\n\n");
            } else {
                pico_cs_buf_append(&sb, "## ");
                pico_cs_buf_append(&sb, role);
                pico_cs_buf_append(&sb, "\n\n");
            }
            if (content) {
                pico_cs_buf_append(&sb, content);
            }
            pico_cs_buf_append(&sb, "\n\n");
        }
    }

    int rc = pico_cs_write_file_atomic_mode(out_path, sb.data ? sb.data : "", sb.len, 0644);
    free(sb.data);
    return rc;
}

void
pico_cli_osc52_copy(const char* text, size_t len)
{
    static const char k_b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!text || len == 0) {
        return;
    }
    if (len > PICO_OSC52_MAX_BYTES) {
        len = PICO_OSC52_MAX_BYTES;
    }
    size_t      b64_len = ((len + 2) / 3) * 4;
    const char* tmux = getenv("TMUX");
    bool        in_tmux = (tmux && tmux[0] != '\0');
    char*       buf = (char*)malloc(b64_len + 48);
    if (!buf) {
        return;
    }
    size_t pos = 0;
    if (in_tmux) {
        memcpy(buf + pos, "\x1bPtmux;\x1b", 8);
        pos += 8;
    }
    memcpy(buf + pos, "\x1b]52;c;", 7);
    pos += 7;
    for (size_t i = 0; i < len; i += 3) {
        unsigned v = ((unsigned)(unsigned char)text[i]) << 16;
        if (i + 1 < len) {
            v |= ((unsigned)(unsigned char)text[i + 1]) << 8;
        }
        if (i + 2 < len) {
            v |= (unsigned)(unsigned char)text[i + 2];
        }
        buf[pos++] = k_b64[(v >> 18) & 0x3F];
        buf[pos++] = k_b64[(v >> 12) & 0x3F];
        buf[pos++] = (i + 1 < len) ? k_b64[(v >> 6) & 0x3F] : '=';
        buf[pos++] = (i + 2 < len) ? k_b64[v & 0x3F] : '=';
    }
    buf[pos++] = '\x07';
    if (in_tmux) {
        memcpy(buf + pos, "\x1b\\", 2);
        pos += 2;
    }
    ssize_t ignored = write(STDOUT_FILENO, buf, pos);
    (void)ignored;
    free(buf);
}

