#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/app_server_thread_ext_priv.h"
#include "cli/session/coding_session_priv.h"

#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
derive_preview_from_msgs(const csilk_json_t* msgs, char* out, size_t cap)
{
    out[0] = '\0';
    if (!msgs || !csilk_json_is_array(msgs)) {
        return;
    }
    size_t n = csilk_json_array_size(msgs);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* m = csilk_json_array_get(msgs, i);
        const char* role = m ? csilk_json_get_string(m, "role") : NULL;
        const char* content = m ? csilk_json_get_string(m, "content") : NULL;
        if (role && strcmp(role, "user") == 0 && content && content[0]) {
            size_t pos = 0;
            for (const char* p = content; *p && pos + 1 < cap; p++) {
                out[pos++] = (*p == '\n' || *p == '\r' || *p == '\t') ? ' ' : *p;
            }
            out[pos] = '\0';
            return;
        }
    }
}

void
th_invalidate_session_cache_locked(thread_host_t* h, const char* thread_id)
{
    for (size_t i = 0; i < h->cache_count; i++) {
        if (!thread_id || strcmp(h->cache[i].thread_id, thread_id) == 0) {
            h->cache[i].sess_mtime_ns = -1;
            h->cache[i].ext_mtime_ns = -1;
        }
    }
}

void
th_refresh_session_cache_locked(thread_host_t* h, bool force_all)
{
    DIR* d = opendir(h->sessions_dir);
    if (!d) {
        h->cache_count = 0;
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        size_t nlen = strlen(ent->d_name);
        if (nlen <= 5 || strcmp(ent->d_name + nlen - 5, ".json") != 0) {
            continue;
        }
        if (nlen > 9 && strcmp(ent->d_name + nlen - 9, ".ext.json") == 0) {
            continue;
        }
        char full[PATH_MAX];
        char werr[256] = {0};
        if (!th_check_session_file_safe(h->sessions_dir, ent->d_name, full, sizeof(full), werr, sizeof(werr))) {
            if (force_all && werr[0]) {
                th_add_warning(h, werr);
            }
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        int64_t mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000LL + (int64_t)st.st_mtim.tv_nsec;
        int64_t fsize = (int64_t)st.st_size;

        char sid_base[64] = {0};
        size_t slen = nlen - 5;
        if (slen >= sizeof(sid_base)) {
            continue;
        }
        memcpy(sid_base, ent->d_name, slen);
        sid_base[slen] = '\0';

        char ext_path[PATH_MAX + 32];
        int64_t ext_mtime = 0, ext_size = 0;
        struct stat est;
        bool has_ext = (snprintf(ext_path, sizeof(ext_path), "%s/%s.ext.json", h->sessions_dir, sid_base) < (int)sizeof(ext_path) &&
                        stat(ext_path, &est) == 0 && S_ISREG(est.st_mode));
        if (has_ext) {
            ext_mtime = (int64_t)est.st_mtim.tv_sec * 1000000000LL + (int64_t)est.st_mtim.tv_nsec;
            ext_size = (int64_t)est.st_size;
        }

        size_t idx = h->cache_count;
        for (size_t i = 0; i < h->cache_count; i++) {
            if (strcmp(h->cache[i].filename, ent->d_name) == 0) {
                idx = i;
                break;
            }
        }
        if (idx < h->cache_count && !force_all &&
            h->cache[idx].sess_mtime_ns == mtime_ns && h->cache[idx].sess_size == fsize &&
            h->cache[idx].ext_mtime_ns == ext_mtime && h->cache[idx].ext_size == ext_size) {
            continue;
        }
        int lfd = pico_cs_lock_path(full, false);
        size_t raw_len = 0;
        char* raw = pico_cs_read_file_limited(full, 16 * 1024 * 1024, &raw_len, NULL);
        pico_cs_unlock_path(lfd);
        if (!raw) {
            continue;
        }
        csilk_json_t* root = csilk_json_parse(raw);
        free(raw);
        if (!root || !csilk_json_is_object(root)) {
            csilk_json_free(root);
            continue;
        }
        pico_cli_session_meta_t meta;
        pico_cs_parse_session_meta(root, &meta);
        if (!meta.id[0]) {
            snprintf(meta.id, sizeof(meta.id), "%s", sid_base);
        }
        if (idx == h->cache_count) {
            if (h->cache_count >= h->cache_cap) {
                size_t ncap = h->cache_cap ? h->cache_cap * 2 : 32;
                th_session_cache_t* nc = (th_session_cache_t*)realloc(h->cache, ncap * sizeof(*nc));
                if (!nc) {
                    csilk_json_free(root);
                    break;
                }
                h->cache = nc;
                h->cache_cap = ncap;
            }
            idx = h->cache_count++;
            memset(&h->cache[idx], 0, sizeof(h->cache[idx]));
        }
        th_session_cache_t* c = &h->cache[idx];
        memset(c, 0, sizeof(*c));
        snprintf(c->filename, sizeof(c->filename), "%s", ent->d_name);
        snprintf(c->thread_id, sizeof(c->thread_id), "%s", meta.id);
        snprintf(c->title, sizeof(c->title), "%s", meta.title);
        derive_preview_from_msgs(csilk_json_get(root, "messages"), c->preview, sizeof(c->preview));
        snprintf(c->workspace_root, sizeof(c->workspace_root), "%s", meta.workspace_root);
        snprintf(c->provider, sizeof(c->provider), "%s", meta.provider);
        snprintf(c->model, sizeof(c->model), "%s", meta.model);
        snprintf(c->git_branch, sizeof(c->git_branch), "%s", meta.git_branch);
        snprintf(c->git_commit, sizeof(c->git_commit), "%s", meta.git_commit);
        snprintf(c->forked_from, sizeof(c->forked_from), "%s", meta.forked_from);
        c->created_at = meta.created_at;
        c->updated_at = meta.updated_at;
        c->message_count = meta.message_count;
        c->total_tokens = meta.total_tokens;
        c->sess_mtime_ns = mtime_ns;
        c->sess_size = fsize;
        csilk_json_free(root);

        if (has_ext) {
            int efd = app_server_thread_ext_priv_lock(ext_path, false);
            csilk_json_t* edoc = app_server_thread_ext_priv_read_json_or_empty(ext_path);
            app_server_thread_ext_priv_unlock(efd);
            const char* esid = edoc ? csilk_json_get_string(edoc, "sectionId") : NULL;
            if (esid && esid[0]) {
                snprintf(c->ext_section_id, sizeof(c->ext_section_id), "%s", esid);
            }
            csilk_json_free(edoc);
        }
        c->ext_mtime_ns = ext_mtime;
        c->ext_size = ext_size;
    }
    closedir(d);

    size_t write_idx = 0;
    for (size_t i = 0; i < h->cache_count; i++) {
        char p[PATH_MAX + 128];
        if (snprintf(p, sizeof(p), "%s/%s", h->sessions_dir, h->cache[i].filename) < (int)sizeof(p) &&
            access(p, F_OK) == 0) {
            if (write_idx != i) {
                h->cache[write_idx] = h->cache[i];
            }
            write_idx++;
        }
    }
    h->cache_count = write_idx;
}
