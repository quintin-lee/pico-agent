#include "services/ai/coding/tools/coding_tools_fs_priv.h"
#include "services/ai/coding/context/coding_outline.h"
#include "services/ai/coding/lsp/coding_lsp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/tools/tool_feedback.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

/* -------------------------------------------------------------------------- */
/* Tool 2: list_dir                                                           */
/* -------------------------------------------------------------------------- */

static void
list_dir_walk_paged(const char*   root_real,
                    const char*   dir_path,
                    int           depth,
                    int           max_depth,
                    int           offset,
                    int           limit,
                    int           walk_cap,
                    int*          seen,
                    int*          emitted,
                    bool*         truncated,
                    csilk_json_t* entries)
{
    if (depth > max_depth || *seen >= walk_cap) {
        if (depth <= max_depth && *seen >= walk_cap) {
            *truncated = true;
        }
        return;
    }
    struct dirent** namelist = NULL;
    int             n = scandir(dir_path, &namelist, NULL, alphasort);
    if (n < 0) {
        return;
    }
    for (int i = 0; i < n; i++) {
        struct dirent* ent = namelist[i];
        if (!should_skip_dir(ent->d_name)) {
            if (*seen >= walk_cap) {
                *truncated = true;
            } else {
                char full[PATH_MAX];
                if (snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name) < (int)sizeof(full)) {
                    struct stat st;
                    if (lstat(full, &st) == 0) {
                        (*seen)++;
                        if (*seen >= offset && *emitted < limit) {
                            csilk_json_t* obj = csilk_json_object();
                            csilk_json_add_string(obj, "path", make_relative_display(root_real, full));
                            if (S_ISDIR(st.st_mode)) {
                                csilk_json_add_string(obj, "type", "dir");
                                csilk_json_add_number(obj, "size", 0);
                            } else {
                                csilk_json_add_string(obj, "type", S_ISLNK(st.st_mode) ? "symlink" : "file");
                                csilk_json_add_number(obj, "size", (double)st.st_size);
                            }
                            csilk_json_array_append(entries, obj);
                            (*emitted)++;
                        }
                        if (S_ISDIR(st.st_mode) && depth < max_depth) {
                            list_dir_walk_paged(root_real,
                                                full,
                                                depth + 1,
                                                max_depth,
                                                offset,
                                                limit,
                                                walk_cap,
                                                seen,
                                                emitted,
                                                truncated,
                                                entries);
                        }
                    }
                }
            }
        }
        free(ent);
    }
    free(namelist);
}

char*
coding_tool_exec_list_dir(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* rel_path = csilk_json_get_string(args, "path");
    int         max_depth = (int)db_get_int(args, "max_depth");
    if (max_depth <= 0) {
        max_depth = (int)db_get_int(args, "depth");
    }
    int         max_entries = (int)db_get_int(args, "max_entries");
    if (max_entries <= 0) {
        max_entries = (int)db_get_int(args, "limit");
    }
    int         offset = (int)db_get_int(args, "offset");
    if (offset < 1) {
        offset = 1;
    }
    if (max_depth <= 0) {
        max_depth = 2;
    }
    if (max_depth > 4) {
        max_depth = 4;
    }
    if (max_entries <= 0) {
        max_entries = LIST_DIR_DEFAULT_MAX_ENTRIES;
    }
    if (max_entries > 400) {
        max_entries = 400;
    }

    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               (rel_path && rel_path[0]) ? rel_path : ".",
                               false,
                               allow_outside,
                               false,
                               resolved,
                               sizeof(resolved),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid path", 0);
    }

    struct stat st;
    if (stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) {
        const char* req = (rel_path && rel_path[0]) ? rel_path : ".";
        char* fmsg = ai_tool_feedback_path_not_found(
            ctx->workspace_root, req, "path is not a directory");
        if (fmsg) {
            char* fres = ai_tool_json_error(fmsg, 0);
            free(fmsg);
            return fres;
        }
        return ai_tool_json_error("path is not a directory", 0);
    }

    csilk_json_t* entries = csilk_json_array();
    int           seen = 0;
    int           emitted = 0;
    bool          truncated = false;
    int           walk_cap = 2000;
    list_dir_walk_paged(ctx->workspace_root,
                        resolved,
                        1,
                        max_depth,
                        offset,
                        max_entries,
                        walk_cap,
                        &seen,
                        &emitted,
                        &truncated,
                        entries);
    bool has_more = (seen >= offset + max_entries) || truncated;

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "path", make_relative_display(ctx->workspace_root, resolved));
    csilk_json_add_array(res, "entries", entries);
    csilk_json_add_number(res, "offset", (double)offset);
    csilk_json_add_number(res, "limit", (double)max_entries);
    csilk_json_add_number(res, "total_entries", (double)seen);
    csilk_json_add_bool(res, "has_more", has_more);
    csilk_json_add_bool(res, "truncated", has_more);
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_file_outline(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const csilk_json_t* paths_arr = csilk_json_get_array(args, "paths");
    const char*         single_path = csilk_json_get_string(args, "path");
    int                 max_symbols = (int)db_get_int(args, "max_symbols");
    if (max_symbols <= 0) {
        max_symbols = 120;
    }
    if (max_symbols > 400) {
        max_symbols = 400;
    }

    const char* paths[20];
    size_t      path_count = 0;
    if (paths_arr && csilk_json_is_array(paths_arr)) {
        size_t n = csilk_json_array_size(paths_arr);
        for (size_t i = 0; i < n && path_count < 20; i++) {
            const csilk_json_t* it = csilk_json_array_get(paths_arr, i);
            const char*         p = it ? csilk_json_string_value(it) : NULL;
            if (p && p[0]) {
                paths[path_count++] = p;
            }
        }
    }
    if (path_count == 0 && single_path && single_path[0]) {
        paths[path_count++] = single_path;
    }
    if (path_count == 0) {
        return ai_tool_json_error("paths (array of 1..20 file paths) or path is required", 0);
    }

    csilk_json_t* files_arr = csilk_json_array();
    bool          allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);

    for (size_t i = 0; i < path_count; i++) {
        csilk_json_t* entry = csilk_json_object();
        char          resolved[PATH_MAX];
        char          err_buf[256] = {0};
        if (coding_resolve_path_ex(ctx->workspace_root,
                                   (const char* const*)ctx->extra_writable_dirs,
                                   ctx->extra_writable_dir_count,
                                   paths[i],
                                   false,
                                   allow_outside,
                                   false,
                                   resolved,
                                   sizeof(resolved),
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
            csilk_json_add_string(entry, "path", paths[i]);
            csilk_json_add_string(entry, "error", err_buf[0] ? err_buf : "invalid path");
            csilk_json_array_append(files_arr, entry);
            continue;
        }
        csilk_json_t* syms = NULL;
        int           total_lines = 0;
        bool          truncated = false;
        bool          from_lsp = false;
        if (coding_lsp_document_symbols_if_active(
                ctx->workspace_root, resolved, max_symbols, ctx->cancel_token,
                &syms, &total_lines, &truncated) == 0) {
            from_lsp = true;
        } else if (coding_outline_file(
                resolved, max_symbols, &syms, &total_lines, &truncated, err_buf, sizeof(err_buf)) !=
            0) {
            csilk_json_add_string(entry, "path", make_relative_display(ctx->workspace_root, resolved));
            csilk_json_add_string(entry, "error", err_buf[0] ? err_buf : "outline failed");
            csilk_json_array_append(files_arr, entry);
            continue;
        }
        csilk_json_add_string(entry, "path", make_relative_display(ctx->workspace_root, resolved));
        if (from_lsp) {
            csilk_json_add_string(entry, "source", "lsp");
        }
        csilk_json_add_number(entry, "total_lines", (double)total_lines);
        csilk_json_add_bool(entry, "truncated", truncated);
        csilk_json_add_array(entry, "symbols", syms);
        csilk_json_array_append(files_arr, entry);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "files", files_arr);
    csilk_json_add_number(res, "count", (double)path_count);
    return ai_tool_json_serialize_free(res);
}
