#include "services/ai/coding/tools/coding_tools_search_priv.h"
#include "services/ai/coding/context/coding_artifact.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/policy/path_gate_priv.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <errno.h>
#include <fcntl.h>
#include <ctype.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

#define SEARCH_DEFAULT_MAX_RESULTS 50
#define SEARCH_SPILL_MAX_BYTES (512 * 1024)
#define SEARCH_MAX_PATHS 20

/* -------------------------------------------------------------------------- */
/* Tool 3: search_files                                                       */
/* -------------------------------------------------------------------------- */

char*
coding_tool_exec_search_files(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* pattern = csilk_json_get_string(args, "pattern");
    const char* rel_path = csilk_json_get_string(args, "path");
    const char* glob = csilk_json_get_string(args, "glob");
    bool        case_insensitive = csilk_json_as_bool(csilk_json_get(args, "case_insensitive"), false);
    bool        literal = csilk_json_as_bool(csilk_json_get(args, "literal"), false);
    bool        files_only = csilk_json_as_bool(csilk_json_get(args, "files_only"), false);
    bool        multiline = csilk_json_as_bool(csilk_json_get(args, "multiline"), false);
    const char* output_mode_raw = csilk_json_get_string(args, "output_mode");
    int         search_mode = SEARCH_MODE_CONTENT;
    const char* output_mode_label = "content";
    if (output_mode_raw && output_mode_raw[0]) {
        if (strcasecmp(output_mode_raw, "files_with_matches") == 0 ||
            strcasecmp(output_mode_raw, "files") == 0) {
            search_mode = SEARCH_MODE_FILES;
            output_mode_label = "files_with_matches";
        } else if (strcasecmp(output_mode_raw, "count") == 0) {
            search_mode = SEARCH_MODE_COUNT;
            output_mode_label = "count";
        }
    } else if (files_only) {
        search_mode = SEARCH_MODE_FILES;
        output_mode_label = "files_with_matches";
    }
    int         context_lines = (int)db_get_int(args, "context_lines");
    int         max_results = (int)db_get_int(args, "max_results");
    int         offset = (int)db_get_int(args, "offset");
    const char* sort_by_raw = csilk_json_get_string(args, "sort_by");
    bool        sort_mtime = (sort_by_raw && strcasecmp(sort_by_raw, "mtime") == 0);
    const char* sort_by_label = sort_mtime ? "mtime" : "path";
    if (!pattern || !pattern[0]) {
        return ai_tool_json_error("pattern is required", 0);
    }
    if (offset < 0) {
        offset = 0;
    }
    if (context_lines < 0) {
        context_lines = 0;
    }
    if (context_lines > 5) {
        context_lines = 5;
    }
    if (max_results <= 0) {
        max_results = SEARCH_DEFAULT_MAX_RESULTS;
    }
    if (max_results > 200) {
        max_results = 200;
    }

    /* Collect search targets: `paths` (array, 1..20) takes precedence over `path`
     * (single dir/file). Heap-allocate resolved buffers to avoid an 80 KB stack frame. */
    const csilk_json_t* paths_arr = csilk_json_get_array(args, "paths");
    char                (*resolved_targets)[PATH_MAX] =
        (char (*)[PATH_MAX])calloc(SEARCH_MAX_PATHS, PATH_MAX);
    if (!resolved_targets) {
        return ai_tool_json_error("out of memory", 0);
    }
    const char* targets[SEARCH_MAX_PATHS];
    size_t      target_count = 0;
    bool        allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    char        err_buf[256] = {0};
    if (paths_arr && csilk_json_is_array(paths_arr)) {
        size_t n = csilk_json_array_size(paths_arr);
        for (size_t i = 0; i < n && target_count < SEARCH_MAX_PATHS; i++) {
            const csilk_json_t* it = csilk_json_array_get(paths_arr, i);
            const char*         p = it ? csilk_json_string_value(it) : NULL;
            if (!p || !p[0]) {
                continue;
            }
            if (coding_resolve_path_ex(ctx->workspace_root,
                                       (const char* const*)ctx->extra_writable_dirs,
                                       ctx->extra_writable_dir_count,
                                       p,
                                       false,
                                       allow_outside,
                                       false,
                                       resolved_targets[target_count],
                                       sizeof(resolved_targets[target_count]),
                                       err_buf,
                                       sizeof(err_buf)) != 0) {
                free(resolved_targets);
                return ai_tool_json_error(err_buf[0] ? err_buf : "invalid path", 0);
            }
            targets[target_count] = resolved_targets[target_count];
            target_count++;
        }
    }
    if (target_count == 0) {
        const char* single = (rel_path && rel_path[0]) ? rel_path : ".";
        if (coding_resolve_path_ex(ctx->workspace_root,
                                   (const char* const*)ctx->extra_writable_dirs,
                                   ctx->extra_writable_dir_count,
                                   single,
                                   false,
                                   allow_outside,
                                   false,
                                   resolved_targets[0],
                                   sizeof(resolved_targets[0]),
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
            free(resolved_targets);
            return ai_tool_json_error(err_buf[0] ? err_buf : "invalid path", 0);
        }
        targets[0] = resolved_targets[0];
        target_count = 1;
    }

    csilk_json_t* matches = csilk_json_array();
    bool          truncated = false;
    int           total_matches = 0;
    char          spill_path[256] = {0};

    bool used_rg = search_run_rg_and_drain(
        ctx->workspace_root,
        targets,
        target_count,
        pattern,
        glob,
        case_insensitive,
        literal,
        multiline,
        sort_mtime,
        search_mode,
        context_lines,
        offset,
        max_results,
        &matches,
        &total_matches,
        &truncated,
        spill_path,
        sizeof(spill_path));

    if (!used_rg) {
        if (spill_path[0]) {
            unlink(spill_path);
            spill_path[0] = '\0';
        }
        csilk_json_free(matches);
        matches = csilk_json_array();
        total_matches = 0;
        int found = 0;
        /* The fallback gets its own spill file (created lazily on the first
         * truncated append) so the spill_path contract holds without rg. */
        int    fallback_spill_fd = -1;
        size_t fallback_spill_bytes = 0;
        for (size_t ti = 0; ti < target_count; ti++) {
            /* Create the spill file BEFORE the walk: the fallback sets
             * truncated inside the same call that overflows max_results, so a
             * post-hoc "found >= max_results" check would never fire and the
             * spill_path contract would silently break (mkstemp is cheap and
             * only paid once per search). */
            if (fallback_spill_fd < 0 && spill_path[0] == '\0') {
                snprintf(spill_path, sizeof(spill_path), "/tmp/pico-agent-search-XXXXXX");
                fallback_spill_fd = mkstemp(spill_path);
                if (fallback_spill_fd < 0) {
                    spill_path[0] = '\0';
                }
            }
            coding_search_fallback_walk(ctx->workspace_root,
                                        targets[ti],
                                        pattern,
                                        case_insensitive,
                                        multiline,
                                        literal,
                                        search_mode,
                                        context_lines,
                                        1,
                                        max_results,
                                        &found,
                                        &total_matches,
                                        &truncated,
                                        matches,
                                        fallback_spill_fd,
                                        SEARCH_SPILL_MAX_BYTES,
                                        &fallback_spill_bytes,
                                        spill_path,
                                        sizeof(spill_path));
            if (found >= max_results && truncated) {
                break;
            }
        }
        if (fallback_spill_fd >= 0) {
            close(fallback_spill_fd);
        }
    }
    free(resolved_targets);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "pattern", pattern);
    csilk_json_add_string(res, "output_mode", output_mode_label);
    csilk_json_add_string(res, "sort_by", sort_by_label);
    if (search_mode == SEARCH_MODE_COUNT) {
        csilk_json_add_number(res, "total_matches", (double)total_matches);
    }
    csilk_json_add_array(res, "matches", matches);
    csilk_json_add_bool(res, "truncated", truncated);
    if (truncated && spill_path[0]) {
        csilk_json_add_string(res, "spill_path", spill_path);
        char artifact_id[CODING_ARTIFACT_ID_HEX + 1] = {0};
        if (coding_artifact_store_file(ctx->user_id,
                                       ctx->session_id,
                                       spill_path,
                                       artifact_id,
                                       sizeof(artifact_id),
                                       NULL,
                                       0)) {
            csilk_json_add_string(res, "artifact_id", artifact_id);
        }
        csilk_json_add_string(
            res,
            "hint",
            artifact_id[0]
                ? "Full matches saved to spill_path and artifact_id; inspect with read_file or read_artifact."
                : "Full matches saved to spill_path; inspect with read_file or narrow search_files.");
    }
    return ai_tool_json_serialize_free(res);
}
