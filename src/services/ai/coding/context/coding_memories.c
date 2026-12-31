#include "services/ai/coding/context/coding_memories_priv.h"
#include "common/utf8.h"

#include "cli/session/coding_session_store.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void
coding_memories_priv_normalize_text(const char* src, char* dst, size_t cap)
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
        len = pico_utf8_prefix_len(src, cap - 1);
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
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
        coding_memories_priv_set_err(err_buf, err_cap, "memory content cannot be empty");
        return -1;
    }
    const char* eff_scope = (scope && strcmp(scope, "global") == 0) ? "global" : "workspace";
    char        ws_key[PATH_MAX] = {0};
    if (strcmp(eff_scope, "workspace") == 0) {
        coding_memories_priv_canonical_ws_key(ws_root, ws_key, sizeof(ws_key));
        if (!ws_key[0]) {
            eff_scope = "global";
        }
    }
    char cat[32];
    mem_trim_copy((category && category[0]) ? category : "general", cat, sizeof(cat));
    if (!cat[0]) {
        snprintf(cat, sizeof(cat), "general");
    }

    char norm_new[1024];
    coding_memories_priv_normalize_text(trimmed, norm_new, sizeof(norm_new));

    /* SQLite store is authoritative when available; the JSON document is the
     * degraded fallback. Dedup/limit semantics live in the store module. */
    if (pico_cli_store_ready()) {
        coding_memory_entry_t e;
        memset(&e, 0, sizeof(e));
        snprintf(e.scope, sizeof(e.scope), "%s", eff_scope);
        if (strcmp(eff_scope, "workspace") == 0) {
            snprintf(e.workspace_root, sizeof(e.workspace_root), "%s", ws_key);
        }
        snprintf(e.category, sizeof(e.category), "%s", cat);
        snprintf(e.content, sizeof(e.content), "%s", trimmed);
        e.pinned = pinned;
        int rc = pico_cli_store_memories_save(&e, norm_new, out_id, id_cap);
        if (rc == 1) {
            coding_memories_priv_set_err(
                err_buf, err_cap,
                "local memory limit reached (200 entries); forget old items first");
            return -1;
        }
        if (rc != 0) {
            coding_memories_priv_set_err(err_buf, err_cap, "failed to write memories store");
            return -1;
        }
        return 0;
    }

    char dir[PATH_MAX], file[PATH_MAX];
    if (!coding_memories_priv_get_store_path(dir, sizeof(dir), file, sizeof(file))) {
        coding_memories_priv_set_err(err_buf, err_cap, "failed to resolve PICO_AGENT_HOME");
        return -1;
    }

    int64_t now = (int64_t)time(NULL);

    coding_memories_priv_lock();
    csilk_json_t* arr = coding_memories_priv_load_doc_locked(file);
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
        coding_memories_priv_parse_entry(o, &e);
        bool same_bucket = (strcmp(e.scope, eff_scope) == 0) &&
                           (strcmp(eff_scope, "workspace") != 0 ||
                            strcmp(e.workspace_root, ws_key) == 0);
        if (!updated && same_bucket) {
            char norm_old[1024];
            coding_memories_priv_normalize_text(e.content, norm_old, sizeof(norm_old));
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
            coding_memories_priv_unlock();
            csilk_json_free(arr);
            csilk_json_free(next);
            coding_memories_priv_set_err(
                err_buf, err_cap, "local memory limit reached (200 entries); forget old items first");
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

    int rc = coding_memories_priv_save_doc_locked(dir, file, next);
    coding_memories_priv_unlock();
    csilk_json_free(arr);
    csilk_json_free(next);

    if (rc != 0) {
        coding_memories_priv_set_err(err_buf, err_cap, "failed to write memories.json");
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
        coding_memories_priv_set_err(err_buf, err_cap, "memory id is required");
        return -1;
    }
    if (pico_cli_store_ready()) {
        int rc = pico_cli_store_memories_delete(id);
        if (rc == 1) {
            coding_memories_priv_set_err(err_buf, err_cap, "memory id not found");
            return -1;
        }
        if (rc != 0) {
            coding_memories_priv_set_err(err_buf, err_cap, "failed to update memories store");
            return -1;
        }
        return 0;
    }
    char dir[PATH_MAX], file[PATH_MAX];
    if (!coding_memories_priv_get_store_path(dir, sizeof(dir), file, sizeof(file))) {
        coding_memories_priv_set_err(err_buf, err_cap, "failed to resolve PICO_AGENT_HOME");
        return -1;
    }

    coding_memories_priv_lock();
    csilk_json_t* old = coding_memories_priv_load_doc_locked(file);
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
    int rc = found ? coding_memories_priv_save_doc_locked(dir, file, kept) : -1;
    coding_memories_priv_unlock();
    csilk_json_free(old);
    csilk_json_free(kept);
    if (!found) {
        coding_memories_priv_set_err(err_buf, err_cap, "memory id not found");
        return -1;
    }
    if (rc != 0) {
        coding_memories_priv_set_err(err_buf, err_cap, "failed to update memories.json");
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
    char ws_key[PATH_MAX];
    coding_memories_priv_canonical_ws_key(ws_root, ws_key, sizeof(ws_key));

    if (pico_cli_store_ready()) {
        size_t removed = 0;
        if (pico_cli_store_memories_clear(ws_key, include_global, &removed) != 0) {
            coding_memories_priv_set_err(err_buf, err_cap, "failed to clear memories store");
            return -1;
        }
        if (out_removed) {
            *out_removed = removed;
        }
        return 0;
    }

    char dir[PATH_MAX], file[PATH_MAX];
    if (!coding_memories_priv_get_store_path(dir, sizeof(dir), file, sizeof(file))) {
        coding_memories_priv_set_err(err_buf, err_cap, "failed to resolve PICO_AGENT_HOME");
        return -1;
    }

    coding_memories_priv_lock();
    csilk_json_t* old = coding_memories_priv_load_doc_locked(file);
    csilk_json_t* kept = csilk_json_array();
    size_t        removed = 0;
    size_t        n = csilk_json_array_size(old);
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* o = csilk_json_array_get(old, i);
        if (!o || !csilk_json_is_object(o)) {
            continue;
        }
        coding_memory_entry_t e;
        coding_memories_priv_parse_entry(o, &e);
        bool is_global = (strcmp(e.scope, "global") == 0);
        bool drop = is_global ? include_global : (!ws_key[0] || strcmp(e.workspace_root, ws_key) == 0);
        if (drop) {
            removed++;
        } else {
            csilk_json_add_item(kept, csilk_json_copy(o));
        }
    }
    int rc = (removed > 0) ? coding_memories_priv_save_doc_locked(dir, file, kept) : 0;
    coding_memories_priv_unlock();
    csilk_json_free(old);
    csilk_json_free(kept);
    if (rc != 0) {
        coding_memories_priv_set_err(err_buf, err_cap, "failed to clear memories.json");
        return -1;
    }
    if (out_removed) {
        *out_removed = removed;
    }
    return 0;
}
