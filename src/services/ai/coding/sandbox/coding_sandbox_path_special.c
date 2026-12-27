/**
 * @file coding_sandbox_path_special.c
 * @brief Special-directory expansion (single source of truth), split out of
 *        coding_sandbox_path.c to keep the path resolver under the mandatory
 *        file-size threshold (AGENTS.md: C files must split past 500 lines).
 *
 * Mirrors JeikCode's special_dirs::lookup so the sandboxed shell env and the
 * tool-side path resolution never drift: `$TMPDIR` works in a shell command
 * but `$TMPDIR/x` handed to read/write must resolve to the SAME directory.
 */
#include "services/ai/coding/sandbox/coding_sandbox_path_special_internal.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

bool
coding_special_dir_lookup(const char* name, char* out, size_t cap)
{
    if (!name || !name[0] || !out || cap == 0) {
        return false;
    }
    if (strcasecmp(name, "TMPDIR") == 0 || strcasecmp(name, "TMP") == 0 ||
        strcasecmp(name, "TEMP") == 0) {
        const char* env_tmp = getenv("TMPDIR");
        const char* val = (env_tmp && env_tmp[0]) ? env_tmp : "/tmp";
        return snprintf(out, cap, "%s", val) < (int)cap;
    }
    if (strcasecmp(name, "HOME") == 0) {
        const char* env_home = getenv("HOME");
        if (env_home && env_home[0]) {
            return snprintf(out, cap, "%s", env_home) < (int)cap;
        }
        return false;
    }
    return false;
}

bool
coding_expand_special_prefix(const char* in, char* out, size_t cap)
{
    if (!in || !out || cap == 0) {
        return false;
    }
    /* Tilde: "~" or "~/..." */
    if (in[0] == '~') {
        char home[PATH_MAX];
        if (!coding_special_dir_lookup("HOME", home, sizeof(home))) {
            return false;
        }
        const char* rest = in + 1;
        if (*rest == '\0') {
            return snprintf(out, cap, "%s", home) < (int)cap;
        }
        if (*rest == '/') {
            return snprintf(out, cap, "%s%s", home, rest) < (int)cap;
        }
        return false; /* ~user not supported */
    }
    /* $NAME or ${NAME} */
    if (in[0] == '$') {
        const char* p = in + 1;
        char        name[128];
        size_t      nlen = 0;
        if (*p == '{') {
            p++;
            while (*p && *p != '}' && nlen + 1 < sizeof(name)) {
                name[nlen++] = *p++;
            }
            if (*p != '}') {
                return false; /* unterminated ${...} */
            }
            p++;
        } else {
            while (*p && (isalnum((unsigned char)*p) || *p == '_') && nlen + 1 < sizeof(name)) {
                name[nlen++] = *p++;
            }
        }
        if (nlen == 0) {
            return false;
        }
        name[nlen] = '\0';
        char val[PATH_MAX];
        if (!coding_special_dir_lookup(name, val, sizeof(val))) {
            return false; /* unknown name: leave unexpanded (shell would too) */
        }
        const char* rest = p;
        if (*rest == '\0') {
            return snprintf(out, cap, "%s", val) < (int)cap;
        }
        if (*rest == '/') {
            return snprintf(out, cap, "%s%s", val, rest) < (int)cap;
        }
        return false; /* `$TMPDIRfoo` is not a special-dir reference */
    }
    return false;
}