/**
 * @file coding_user_wrap.c
 * @brief `user-wrap.md` template wrapping for real user prompts
 *        (JeikCode UserWrapHook port, single-template v1).
 *
 * Guarantees (mirroring JeikCode):
 * - Last real user message only: callers apply this at prompt submission,
 *   never to system/synthetic/tool/steer content.
 * - Prefix stability: system messages and tool outputs are untouched.
 * - Hot reload: mtime+size cached; a disk edit is picked up next turn.
 * - Fail-open: missing/oversized/placeholder-less templates return the input
 *   verbatim, so a stray file can never block or swallow a question.
 */
#include "services/ai/coding/context/coding_user_wrap.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define UW_MAX_TEMPLATE_BYTES (32u * 1024u)
#define UW_MAX_INPUT_BYTES (256u * 1024u)

typedef struct {
    char     path[PATH_MAX];
    long     mtime;
    long     size;
    bool     valid;    /* cache holds a usable template            */
    bool     resolved; /* resolution already attempted this stat   */
    char*    template_text;
    size_t   template_len;
} uw_cache_t;

static pthread_mutex_t s_uw_lock = PTHREAD_MUTEX_INITIALIZER;
static uw_cache_t      s_uw_cache = {0};

static bool
uw_get_pico_home(char* out, size_t cap)
{
    const char* env_home = getenv("PICO_AGENT_HOME");
    if (env_home && env_home[0]) {
        return snprintf(out, cap, "%s", env_home) < (int)cap;
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        return snprintf(out, cap, "%s/.pico-agent", home) < (int)cap;
    }
    return false;
}

/* Resolve the active template path: project-level first, then global. */
static bool
uw_resolve_path(const char* workspace_root, char* out, size_t cap)
{
    if (workspace_root && workspace_root[0]) {
        if (snprintf(out, cap, "%s/user-wrap.md", workspace_root) < (int)cap) {
            struct stat st;
            if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) {
                return true;
            }
        }
    }
    char home[PATH_MAX];
    if (uw_get_pico_home(home, sizeof(home))) {
        if (snprintf(out, cap, "%s/user-wrap.md", home) < (int)cap) {
            struct stat st;
            if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) {
                return true;
            }
        }
    }
    return false;
}

/* Read the whole file; returns a heap buffer (caller frees) or NULL. */
static char*
uw_read_file(const char* path, size_t* out_len)
{
    FILE* f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || (size_t)sz > UW_MAX_TEMPLATE_BYTES) {
        fclose(f);
        return NULL;
    }
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    /* Trim trailing whitespace (JeikCode read_trimmed_cached semantics). */
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' ||
                     buf[n - 1] == '\t')) {
        buf[--n] = '\0';
    }
    *out_len = n;
    return buf;
}

static const char*
uw_find_placeholder(const char* tpl, size_t tpl_len, size_t* ph_off)
{
    const char* needle = "{{input}}";
    size_t      nl = strlen(needle);
    if (tpl_len < nl) {
        return NULL;
    }
    for (size_t i = 0; i + nl <= tpl_len; i++) {
        if (memcmp(tpl + i, needle, nl) == 0) {
            *ph_off = i;
            return needle;
        }
    }
    return NULL;
}

/* Refresh the cache if the resolved file changed (or is newly resolved). */
static bool
uw_cache_refresh_locked(const char* workspace_root)
{
    char path[PATH_MAX];
    if (!uw_resolve_path(workspace_root, path, sizeof(path))) {
        s_uw_cache.valid = false;
        s_uw_cache.resolved = false;
        free(s_uw_cache.template_text);
        s_uw_cache.template_text = NULL;
        s_uw_cache.template_len = 0;
        return false;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        s_uw_cache.valid = false;
        return false;
    }
    bool same = s_uw_cache.valid && s_uw_cache.resolved &&
                strcmp(s_uw_cache.path, path) == 0 && s_uw_cache.mtime == (long)st.st_mtime &&
                s_uw_cache.size == (long)st.st_size;
    if (same) {
        return true;
    }
    size_t tlen = 0;
    char*  text = uw_read_file(path, &tlen);
    if (!text) {
        s_uw_cache.valid = false;
        return false;
    }
    size_t ph_off = 0;
    if (!uw_find_placeholder(text, tlen, &ph_off)) {
        /* Template without {{input}}: fail open, treat as inactive. */
        free(text);
        s_uw_cache.valid = false;
        return false;
    }
    free(s_uw_cache.template_text);
    snprintf(s_uw_cache.path, sizeof(s_uw_cache.path), "%s", path);
    s_uw_cache.mtime = (long)st.st_mtime;
    s_uw_cache.size = (long)st.st_size;
    s_uw_cache.template_text = text;
    s_uw_cache.template_len = tlen;
    s_uw_cache.valid = true;
    s_uw_cache.resolved = true;
    return true;
}

char*
coding_user_wrap_apply(const char* workspace_root, const char* input)
{
    if (!input) {
        input = "";
    }
    size_t in_len = strlen(input);
    if (in_len > UW_MAX_INPUT_BYTES) {
        in_len = UW_MAX_INPUT_BYTES;
    }

    pthread_mutex_lock(&s_uw_lock);
    if (!uw_cache_refresh_locked(workspace_root) || !s_uw_cache.valid) {
        pthread_mutex_unlock(&s_uw_lock);
        char* copy = (char*)malloc(in_len + 1);
        if (!copy) {
            return NULL;
        }
        memcpy(copy, input, in_len);
        copy[in_len] = '\0';
        return copy;
    }

    const char* tpl = s_uw_cache.template_text;
    size_t      tpl_len = s_uw_cache.template_len;
    size_t      ph_off = 0;
    uw_find_placeholder(tpl, tpl_len, &ph_off);
    size_t prefix_len = ph_off;
    size_t suffix_off = ph_off + strlen("{{input}}");
    size_t suffix_len = tpl_len - suffix_off;

    size_t out_len = prefix_len + in_len + suffix_len;
    char*  out = (char*)malloc(out_len + 1);
    pthread_mutex_unlock(&s_uw_lock);
    if (!out) {
        return NULL;
    }
    memcpy(out, tpl, prefix_len);
    memcpy(out + prefix_len, input, in_len);
    memcpy(out + prefix_len + in_len, tpl + suffix_off, suffix_len);
    out[out_len] = '\0';
    return out;
}

void
coding_user_wrap_cache_reset(void)
{
    pthread_mutex_lock(&s_uw_lock);
    s_uw_cache.valid = false;
    s_uw_cache.resolved = false;
    s_uw_cache.path[0] = '\0';
    s_uw_cache.mtime = 0;
    s_uw_cache.size = 0;
    free(s_uw_cache.template_text);
    s_uw_cache.template_text = NULL;
    s_uw_cache.template_len = 0;
    pthread_mutex_unlock(&s_uw_lock);
}