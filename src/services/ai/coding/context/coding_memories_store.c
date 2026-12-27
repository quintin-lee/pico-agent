#include "services/ai/coding/context/coding_memories_priv.h"
#include "services/ai/coding/worktree/coding_worktree.h"

#include "cli/session/coding_session_store.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static pthread_mutex_t s_mem_lock = PTHREAD_MUTEX_INITIALIZER;

void
coding_memories_priv_lock(void)
{
    pthread_mutex_lock(&s_mem_lock);
}

void
coding_memories_priv_unlock(void)
{
    pthread_mutex_unlock(&s_mem_lock);
}

void
coding_memories_priv_set_err(char* err_buf, size_t err_cap, const char* msg)
{
    if (err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "%s", msg ? msg : "memory error");
    }
}

bool
coding_memories_priv_get_store_path(char* out_dir, size_t dir_cap, char* out_file, size_t file_cap)
{
    const char* env = getenv("PICO_AGENT_HOME");
    char        base[PATH_MAX];
    if (env && env[0]) {
        if (snprintf(base, sizeof(base), "%s", env) >= (int)sizeof(base)) {
            return false;
        }
    } else {
        const char* home = getenv("HOME");
        if (!home || !home[0] ||
            snprintf(base, sizeof(base), "%s/.pico-agent", home) >= (int)sizeof(base)) {
            return false;
        }
    }
    if (snprintf(out_dir, dir_cap, "%s/memories", base) >= (int)dir_cap) {
        return false;
    }
    if (snprintf(out_file, file_cap, "%s/memories.json", out_dir) >= (int)file_cap) {
        return false;
    }
    return true;
}

static void
mem_mkdir_p(const char* path, mode_t mode)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) {
        return;
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, mode);
            *p = '/';
        }
    }
    (void)mkdir(tmp, mode);
}

void
coding_memories_priv_canonical_ws_key(const char* ws_root, char* out_key, size_t cap)
{
    if (!out_key || cap == 0) {
        return;
    }
    out_key[0] = '\0';
    if (!ws_root || !ws_root[0]) {
        return;
    }
    char real_p[PATH_MAX];
    if (realpath(ws_root, real_p)) {
        char main_repo[PATH_MAX];
        if (coding_worktree_resolve_verified_main_repo(real_p, main_repo, sizeof(main_repo))) {
            snprintf(out_key, cap, "%s", main_repo);
            return;
        }
        snprintf(out_key, cap, "%s", real_p);
        return;
    }
    snprintf(out_key, cap, "%s", ws_root);
}

csilk_json_t*
coding_memories_priv_load_doc_locked(const char* file_path)
{
    FILE* f = fopen(file_path, "r");
    if (!f) {
        return csilk_json_array();
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return csilk_json_array();
    }
    long sz = ftell(f);
    if (sz <= 0 || sz > 2 * 1024 * 1024) {
        fclose(f);
        return csilk_json_array();
    }
    rewind(f);
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return csilk_json_array();
    }
    size_t nr = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[nr] = '\0';
    csilk_json_t* doc = csilk_json_parse(buf);
    free(buf);
    if (!doc || !csilk_json_is_array(doc)) {
        csilk_json_free(doc);
        return csilk_json_array();
    }
    return doc;
}

int
coding_memories_priv_save_doc_locked(const char*         dir_path,
                                     const char*         file_path,
                                     const csilk_json_t* arr)
{
    mem_mkdir_p(dir_path, 0700);
    size_t len = 0;
    char*  data = csilk_json_serialize((csilk_json_t*)arr, &len);
    if (!data) {
        return -1;
    }
    char tmp[PATH_MAX + 32];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", file_path, (long)getpid()) >= (int)sizeof(tmp)) {
        free(data);
        return -1;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        free(data);
        return -1;
    }
    size_t off = 0;
    int    rc = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) {
                continue;
            }
            rc = -1;
            break;
        }
        off += (size_t)w;
    }
    if (close(fd) != 0) {
        rc = -1;
    }
    free(data);
    if (rc == 0 && rename(tmp, file_path) != 0) {
        rc = -1;
    }
    if (rc != 0) {
        (void)unlink(tmp);
    }
    return rc;
}

void
coding_memories_priv_parse_entry(const csilk_json_t* o, coding_memory_entry_t* out)
{
    memset(out, 0, sizeof(*out));
    const char* s = csilk_json_get_string(o, "id");
    if (s) snprintf(out->id, sizeof(out->id), "%s", s);
    s = csilk_json_get_string(o, "scope");
    snprintf(out->scope, sizeof(out->scope), "%s", (s && s[0]) ? s : "workspace");
    s = csilk_json_get_string(o, "workspace_root");
    if (s) snprintf(out->workspace_root, sizeof(out->workspace_root), "%s", s);
    s = csilk_json_get_string(o, "category");
    snprintf(out->category, sizeof(out->category), "%s", (s && s[0]) ? s : "general");
    s = csilk_json_get_string(o, "content");
    if (s) snprintf(out->content, sizeof(out->content), "%s", s);
    out->pinned = (csilk_json_get_bool(o, "pinned") != 0);
    const csilk_json_t* ca = csilk_json_get(o, "created_at");
    if (ca && csilk_json_is_number(ca)) out->created_at = (int64_t)csilk_json_number_value(ca);
    const csilk_json_t* ua = csilk_json_get(o, "updated_at");
    if (ua && csilk_json_is_number(ua)) out->updated_at = (int64_t)csilk_json_number_value(ua);
}

static int
mem_entry_cmp(const void* a, const void* b)
{
    const coding_memory_entry_t* ea = (const coding_memory_entry_t*)a;
    const coding_memory_entry_t* eb = (const coding_memory_entry_t*)b;
    if (ea->pinned != eb->pinned) {
        return ea->pinned ? -1 : 1;
    }
    bool a_ws = (strcmp(ea->scope, "workspace") == 0);
    bool b_ws = (strcmp(eb->scope, "workspace") == 0);
    if (a_ws != b_ws) {
        return a_ws ? -1 : 1;
    }
    if (ea->updated_at != eb->updated_at) {
        return (ea->updated_at > eb->updated_at) ? -1 : 1;
    }
    return strcmp(ea->id, eb->id);
}

int
coding_memories_list(const char*            ws_root,
                     bool                   include_global,
                     coding_memory_entry_t* out_items,
                     size_t                 max_items,
                     size_t*                out_count)
{
    if (out_count) {
        *out_count = 0;
    }
    char ws_key[PATH_MAX];
    coding_memories_priv_canonical_ws_key(ws_root, ws_key, sizeof(ws_key));

    /* SQLite store is authoritative when available (same ordering rules as
     * the legacy qsort below); the JSON document is the degraded fallback. */
    if (pico_cli_store_ready()) {
        size_t n = 0;
        (void)pico_cli_store_memories_list(ws_key, include_global, out_items, max_items, &n);
        if (out_count) {
            *out_count = n;
        }
        return 0;
    }

    char dir[PATH_MAX], file[PATH_MAX];
    if (!coding_memories_priv_get_store_path(dir, sizeof(dir), file, sizeof(file))) {
        return 0;
    }

    coding_memories_priv_lock();
    csilk_json_t* arr = coding_memories_priv_load_doc_locked(file);
    coding_memories_priv_unlock();

    size_t                 n = csilk_json_array_size(arr);
    coding_memory_entry_t* tmp =
        (n > 0) ? (coding_memory_entry_t*)calloc(n, sizeof(*tmp)) : NULL;
    size_t matched = 0;
    if (tmp) {
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* o = csilk_json_array_get(arr, i);
            if (!o || !csilk_json_is_object(o)) {
                continue;
            }
            coding_memory_entry_t e;
            coding_memories_priv_parse_entry(o, &e);
            bool is_global = (strcmp(e.scope, "global") == 0);
            if (is_global) {
                if (include_global) {
                    tmp[matched++] = e;
                }
            } else if (!ws_key[0] || strcmp(e.workspace_root, ws_key) == 0) {
                tmp[matched++] = e;
            }
        }
        if (matched > 1) {
            qsort(tmp, matched, sizeof(*tmp), mem_entry_cmp);
        }
        size_t take = (out_items && max_items > 0) ? (matched < max_items ? matched : max_items) : 0;
        for (size_t i = 0; i < take; i++) {
            out_items[i] = tmp[i];
        }
        if (out_count) {
            *out_count = out_items ? take : matched;
        }
        free(tmp);
    }
    csilk_json_free(arr);
    return 0;
}

char*
coding_memories_build_prompt(const char* ws_root, int max_bytes)
{
    if (max_bytes <= 0) {
        max_bytes = CODING_MEMORY_DEFAULT_MAX_BYTES;
    } else if (max_bytes < 512) {
        max_bytes = 512;
    } else if (max_bytes > 32768) {
        max_bytes = 32768;
    }

    coding_memory_entry_t items[CODING_MEMORY_MAX_ENTRIES];
    size_t                cnt = 0;
    coding_memories_list(ws_root, true, items, CODING_MEMORY_MAX_ENTRIES, &cnt);
    if (cnt == 0) {
        return NULL;
    }

    size_t cap = (size_t)max_bytes + 128;
    char*  buf = (char*)malloc(cap);
    if (!buf) {
        return NULL;
    }
    size_t used = (size_t)snprintf(buf,
                                   cap,
                                   "\n\n[LOCAL MEMORIES]\n"
                                   "User preferences/facts (lower priority than prompt and AGENTS.md):\n");
    size_t added = 0;
    for (size_t i = 0; i < cnt; i++) {
        char line[1200];
        int  ln = snprintf(line,
                           sizeof(line),
                           "- [%s%s/%s] %s\n",
                           items[i].id,
                           items[i].pinned ? "*" : "",
                           items[i].scope,
                           items[i].content);
        if (ln <= 0 || used + (size_t)ln + 2 >= (size_t)max_bytes) {
            break;
        }
        memcpy(buf + used, line, (size_t)ln);
        used += (size_t)ln;
        buf[used] = '\0';
        added++;
    }
    if (added == 0) {
        free(buf);
        return NULL;
    }
    return buf;
}
