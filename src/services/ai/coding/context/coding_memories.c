#include "services/ai/coding/context/coding_memories.h"
#include "services/ai/coding/worktree/coding_worktree.h"
#include "csilk/core/json/json.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t s_mem_lock = PTHREAD_MUTEX_INITIALIZER;

static void
mem_set_err(char* err_buf, size_t err_cap, const char* msg)
{
    if (err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "%s", msg ? msg : "memory error");
    }
}

static bool
mem_get_store_path(char* out_dir, size_t dir_cap, char* out_file, size_t file_cap)
{
    const char* env = getenv("PICO_AGENT_HOME");
    char        base[PATH_MAX];
    if (env && env[0]) {
        if (snprintf(base, sizeof(base), "%s", env) >= (int)sizeof(base)) {
            return false;
        }
    } else {
        const char* home = getenv("HOME");
        if (!home || !home[0] || snprintf(base, sizeof(base), "%s/.pico-agent", home) >= (int)sizeof(base)) {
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

static void
mem_canonical_ws_key(const char* ws_root, char* out_key, size_t cap)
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

static void
mem_normalize_text(const char* src, char* dst, size_t cap)
{
    if (!dst || cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }
    size_t pos = 0;
    bool   in_ws = true;
    for (const unsigned char* p = (const unsigned char*)src; *p && pos + 1 < cap; p++) {
        if (isspace(*p)) {
            if (!in_ws && pos + 1 < cap) {
                dst[pos++] = ' ';
                in_ws = true;
            }
        } else {
            dst[pos++] = (char)tolower(*p);
            in_ws = false;
        }
    }
    while (pos > 0 && dst[pos - 1] == ' ') {
        pos--;
    }
    dst[pos] = '\0';
}

static void
mem_trim_copy(const char* src, char* dst, size_t cap)
{
    if (!dst || cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }
    while (*src && isspace((unsigned char)*src)) {
        src++;
    }
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) {
        len--;
    }
    if (len >= cap) {
        len = cap - 1;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static csilk_json_t*
mem_load_doc_locked(const char* file_path)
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

static int
mem_save_doc_locked(const char* dir_path, const char* file_path, const csilk_json_t* arr)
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

static void
mem_parse_entry(const csilk_json_t* o, coding_memory_entry_t* out)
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

static void
mem_generate_id(const csilk_json_t* arr, char* out_id, size_t cap)
{
    static uint32_t s_seq = 0;
    s_seq++;
    unsigned int rnd = (unsigned int)time(NULL) ^ ((unsigned int)getpid() << 8) ^ (s_seq * 2654435761U);
    for (int attempt = 0; attempt < 16; attempt++) {
        snprintf(out_id, cap, "mem_%08x", rnd + (unsigned int)attempt);
        bool exists = false;
        size_t n = csilk_json_array_size(arr);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* it = csilk_json_array_get(arr, i);
            const char*         id = it ? csilk_json_get_string(it, "id") : NULL;
            if (id && strcmp(id, out_id) == 0) {
                exists = true;
                break;
            }
        }
        if (!exists) {
            return;
        }
    }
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
    char dir[PATH_MAX], file[PATH_MAX];
    if (!mem_get_store_path(dir, sizeof(dir), file, sizeof(file))) {
        return 0;
    }
    char ws_key[PATH_MAX];
    mem_canonical_ws_key(ws_root, ws_key, sizeof(ws_key));

    pthread_mutex_lock(&s_mem_lock);
    csilk_json_t* arr = mem_load_doc_locked(file);
    pthread_mutex_unlock(&s_mem_lock);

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
            mem_parse_entry(o, &e);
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

int
coding_memories_save(const char* ws_root,
                     const char* scope,
                     const char* category,
                     const char* content,
                     bool        pinned,
                     char*       out_id,
                     size_t      id_cap,
                     char*       err_buf,
                     size_t      err_cap)
{
    char trimmed[1024];
    mem_trim_copy(content, trimmed, sizeof(trimmed));
    if (!trimmed[0]) {
        mem_set_err(err_buf, err_cap, "memory content cannot be empty");
        return -1;
    }
    const char* eff_scope = (scope && strcmp(scope, "global") == 0) ? "global" : "workspace";
    char        ws_key[PATH_MAX] = {0};
    if (strcmp(eff_scope, "workspace") == 0) {
        mem_canonical_ws_key(ws_root, ws_key, sizeof(ws_key));
        if (!ws_key[0]) {
            eff_scope = "global";
        }
    }
    char cat[32];
    mem_trim_copy((category && category[0]) ? category : "general", cat, sizeof(cat));
    if (!cat[0]) {
        snprintf(cat, sizeof(cat), "general");
    }

    char dir[PATH_MAX], file[PATH_MAX];
    if (!mem_get_store_path(dir, sizeof(dir), file, sizeof(file))) {
        mem_set_err(err_buf, err_cap, "failed to resolve PICO_AGENT_HOME");
        return -1;
    }

    char norm_new[1024];
    mem_normalize_text(trimmed, norm_new, sizeof(norm_new));
    int64_t now = (int64_t)time(NULL);

    pthread_mutex_lock(&s_mem_lock);
    csilk_json_t* arr = mem_load_doc_locked(file);
    csilk_json_t* next = csilk_json_array();
    size_t        n = csilk_json_array_size(arr);
    char          saved_id[32] = {0};
    bool          updated = false;

    for (size_t i = 0; i < n; i++) {
        csilk_json_t* o = csilk_json_array_get(arr, i);
        if (!o || !csilk_json_is_object(o)) {
            continue;
        }
        coding_memory_entry_t e;
        mem_parse_entry(o, &e);
        bool same_bucket = (strcmp(e.scope, eff_scope) == 0) &&
                           (strcmp(eff_scope, "workspace") != 0 ||
                            strcmp(e.workspace_root, ws_key) == 0);
        if (!updated && same_bucket) {
            char norm_old[1024];
            mem_normalize_text(e.content, norm_old, sizeof(norm_old));
            if (strcmp(norm_old, norm_new) == 0) {
                csilk_json_t* rep = csilk_json_object();
                csilk_json_add_string(rep, "id", e.id);
                csilk_json_add_string(rep, "scope", eff_scope);
                if (e.workspace_root[0]) {
                    csilk_json_add_string(rep, "workspace_root", e.workspace_root);
                }
                csilk_json_add_string(rep, "category", cat);
                csilk_json_add_string(rep, "content", trimmed);
                csilk_json_add_bool(rep, "pinned", pinned || e.pinned);
                csilk_json_add_number(rep, "created_at", (double)(e.created_at > 0 ? e.created_at : now));
                csilk_json_add_number(rep, "updated_at", (double)now);
                csilk_json_add_item(next, rep);
                snprintf(saved_id, sizeof(saved_id), "%s", e.id);
                updated = true;
                continue;
            }
        }
        csilk_json_add_item(next, csilk_json_copy(o));
    }

    if (!updated) {
        if (n >= CODING_MEMORY_MAX_ENTRIES) {
            pthread_mutex_unlock(&s_mem_lock);
            csilk_json_free(arr);
            csilk_json_free(next);
            mem_set_err(err_buf, err_cap, "local memory limit reached (200 entries); forget old items first");
            return -1;
        }
        mem_generate_id(next, saved_id, sizeof(saved_id));
        csilk_json_t* obj = csilk_json_object();
        csilk_json_add_string(obj, "id", saved_id);
        csilk_json_add_string(obj, "scope", eff_scope);
        if (ws_key[0]) {
            csilk_json_add_string(obj, "workspace_root", ws_key);
        }
        csilk_json_add_string(obj, "category", cat);
        csilk_json_add_string(obj, "content", trimmed);
        csilk_json_add_bool(obj, "pinned", pinned);
        csilk_json_add_number(obj, "created_at", (double)now);
        csilk_json_add_number(obj, "updated_at", (double)now);
        csilk_json_add_item(next, obj);
    }

    int rc = mem_save_doc_locked(dir, file, next);
    pthread_mutex_unlock(&s_mem_lock);
    csilk_json_free(arr);
    csilk_json_free(next);

    if (rc != 0) {
        mem_set_err(err_buf, err_cap, "failed to write memories.json");
        return -1;
    }
    if (out_id && id_cap > 0) {
        snprintf(out_id, id_cap, "%s", saved_id);
    }
    return 0;
}

int
coding_memories_delete(const char* id, char* err_buf, size_t err_cap)
{
    if (!id || !id[0]) {
        mem_set_err(err_buf, err_cap, "memory id is required");
        return -1;
    }
    char dir[PATH_MAX], file[PATH_MAX];
    if (!mem_get_store_path(dir, sizeof(dir), file, sizeof(file))) {
        mem_set_err(err_buf, err_cap, "failed to resolve PICO_AGENT_HOME");
        return -1;
    }

    pthread_mutex_lock(&s_mem_lock);
    csilk_json_t* old = mem_load_doc_locked(file);
    csilk_json_t* kept = csilk_json_array();
    bool          found = false;
    size_t        n = csilk_json_array_size(old);
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* o = csilk_json_array_get(old, i);
        const char*   eid = (o && csilk_json_is_object(o)) ? csilk_json_get_string(o, "id") : NULL;
        if (eid && strcmp(eid, id) == 0) {
            found = true;
            continue;
        }
        csilk_json_add_item(kept, csilk_json_copy(o));
    }
    int rc = found ? mem_save_doc_locked(dir, file, kept) : -1;
    pthread_mutex_unlock(&s_mem_lock);
    csilk_json_free(old);
    csilk_json_free(kept);
    if (!found) {
        mem_set_err(err_buf, err_cap, "memory id not found");
        return -1;
    }
    if (rc != 0) {
        mem_set_err(err_buf, err_cap, "failed to update memories.json");
        return -1;
    }
    return 0;
}

int
coding_memories_clear(const char* ws_root,
                      bool        include_global,
                      size_t*     out_removed,
                      char*       err_buf,
                      size_t      err_cap)
{
    if (out_removed) {
        *out_removed = 0;
    }
    char dir[PATH_MAX], file[PATH_MAX];
    if (!mem_get_store_path(dir, sizeof(dir), file, sizeof(file))) {
        mem_set_err(err_buf, err_cap, "failed to resolve PICO_AGENT_HOME");
        return -1;
    }
    char ws_key[PATH_MAX];
    mem_canonical_ws_key(ws_root, ws_key, sizeof(ws_key));

    pthread_mutex_lock(&s_mem_lock);
    csilk_json_t* old = mem_load_doc_locked(file);
    csilk_json_t* kept = csilk_json_array();
    size_t        removed = 0;
    size_t        n = csilk_json_array_size(old);
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* o = csilk_json_array_get(old, i);
        if (!o || !csilk_json_is_object(o)) {
            continue;
        }
        coding_memory_entry_t e;
        mem_parse_entry(o, &e);
        bool is_global = (strcmp(e.scope, "global") == 0);
        bool drop = is_global ? include_global : (!ws_key[0] || strcmp(e.workspace_root, ws_key) == 0);
        if (drop) {
            removed++;
        } else {
            csilk_json_add_item(kept, csilk_json_copy(o));
        }
    }
    int rc = (removed > 0) ? mem_save_doc_locked(dir, file, kept) : 0;
    pthread_mutex_unlock(&s_mem_lock);
    csilk_json_free(old);
    csilk_json_free(kept);
    if (rc != 0) {
        mem_set_err(err_buf, err_cap, "failed to clear memories.json");
        return -1;
    }
    if (out_removed) {
        *out_removed = removed;
    }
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
                                   "Cross-session preferences and facts saved by the user (lowest priority vs explicit prompt and AGENTS.md):\n");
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
