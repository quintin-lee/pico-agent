#include "cli/app_server/host/thread_host_files_priv.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

/* workspace/file RPC handlers. Workspace targets resolve exactly like the
 * repo RPCs (th_resolve_repo_target); every path is joined onto the resolved
 * cwd and containment-checked by the pure core in thread_host_files.c. */

static bool
resolve_target_path(thread_host_t*      h,
                    const csilk_json_t* params,
                    const char*         path_field,
                    char**              out_abs,
                    char**              out_rel,
                    char*               err,
                    size_t              err_cap)
{
    th_repo_target_t t;
    if (!th_resolve_repo_target(h, params, &t, err, err_cap)) return false;
    const char* rel = path_field ? csilk_json_get_string(params, path_field) : NULL;
    if (!rel) rel = "";
    char* abs = (char*)malloc(PATH_MAX);
    if (!abs) { snprintf(err, err_cap, "out of memory"); return false; }
    if (!th_files_resolve_rooted(t.cwd, rel, abs, PATH_MAX, err, err_cap)) {
        free(abs);
        return false;
    }
    char* rel_copy = (char*)malloc(strlen(rel) + 1);
    if (!rel_copy) { free(abs); snprintf(err, err_cap, "out of memory"); return false; }
    strcpy(rel_copy, rel);
    *out_abs = abs;
    *out_rel = rel_copy;
    return true;
}

static void
parent_rel(char* buf, size_t cap, const char* rel)
{
    const char* slash = rel ? strrchr(rel, '/') : NULL;
    if (!rel || !rel[0]) { snprintf(buf, cap, "%s", ""); return; }
    if (!slash) { snprintf(buf, cap, "%s", ""); return; }
    size_t n = (size_t)(slash - rel);
    if (n >= cap) n = cap - 1;
    memcpy(buf, rel, n);
    buf[n] = '\0';
}

void
th_handle_file_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    char err[256] = {0};
    char *abs = NULL, *rel = NULL;
    if (!resolve_target_path(h, params, "path", &abs, &rel, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err);
        return;
    }
    bool truncated = false;
    csilk_json_t* entries = th_files_list_dir(abs, rel[0] ? rel : NULL, &truncated, err, sizeof(err));
    if (!entries) {
        th_send_error(h, id_node, -32602, err);
        free(abs); free(rel);
        return;
    }
    /* Re-key each entry with its root-relative path (core returns names only). */
    char rel_prefix[PATH_MAX];
    if (rel[0]) {
        int pn = snprintf(rel_prefix, sizeof(rel_prefix), "%s/", rel);
        if (pn < 0 || (size_t)pn >= sizeof(rel_prefix)) {
            csilk_json_free(entries);
            th_send_error(h, id_node, -32602, "path too long");
            free(abs); free(rel);
            return;
        }
    } else {
        rel_prefix[0] = '\0';
    }
    csilk_json_t* rekeyed = csilk_json_array();
    size_t n = csilk_json_array_size(entries);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* e = csilk_json_array_get(entries, i);
        const char* nm_s = csilk_json_get_string(e, "name");
        if (!nm_s) nm_s = "";
        char full[PATH_MAX];
        int fn = snprintf(full, sizeof(full), "%s%s", rel_prefix, nm_s);
        if (fn < 0 || (size_t)fn >= sizeof(full)) {
            continue;
        }
        csilk_json_t* with_path = csilk_json_object();
        csilk_json_add_string(with_path, "path", full);
        csilk_json_add_string(with_path, "name", nm_s);
        const char* kind_s = csilk_json_get_string(e, "kind");
        csilk_json_add_string(with_path, "kind", kind_s ? kind_s : "file");
        csilk_json_add_int(with_path, "size",
                           csilk_json_as_int64(csilk_json_get(e, "size"), 0));
        csilk_json_add_int(with_path, "mtimeMs",
                           csilk_json_as_int64(csilk_json_get(e, "mtimeMs"), 0));
        csilk_json_array_append(rekeyed, with_path);
    }
    csilk_json_free(entries);
    char parent[PATH_MAX];
    parent_rel(parent, sizeof(parent), rel);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "entries", rekeyed);
    csilk_json_add_string(res, "parent", parent);
    csilk_json_add_bool(res, "truncated", truncated);
    th_send_result(h, id_node, res);
    free(abs); free(rel);
}

void
th_handle_file_read(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    char err[256] = {0};
    char *abs = NULL, *rel = NULL;
    if (!resolve_target_path(h, params, "path", &abs, &rel, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err);
        return;
    }
    /* Let th_files_read apply per-type defaults (1 MiB text / 4 MiB image)
     * when maxBytes is omitted or non-positive; clamp explicit values to the
     * image ceiling so images up to TH_FILES_MAX_IMAGE_BYTES are not truncated. */
    const csilk_json_t* max_node = params ? csilk_json_get(params, "maxBytes") : NULL;
    int64_t raw_max = max_node ? csilk_json_as_int64(max_node, 0) : 0;
    size_t max_bytes = 0;
    if (raw_max > 0) {
        max_bytes = (size_t)raw_max;
        if (max_bytes > TH_FILES_MAX_IMAGE_BYTES) {
            max_bytes = TH_FILES_MAX_IMAGE_BYTES;
        }
    }
    th_files_read_t r;
    if (!th_files_read(abs, max_bytes, &r, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err);
        free(abs); free(rel);
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "encoding", r.encoding);
    csilk_json_add_int(res, "size", r.size);
    if (strcmp(r.encoding, "binary-unsupported") != 0 && r.content) {
        csilk_json_add_string(res, "content", r.content);
        if (strcmp(r.encoding, "utf8") == 0) {
            csilk_json_add_bool(res, "truncated", r.truncated);
        } else {
            csilk_json_add_string(res, "mime", r.mime);
        }
    }
    th_send_result(h, id_node, res);
    th_files_read_free(&r);
    free(abs); free(rel);
}