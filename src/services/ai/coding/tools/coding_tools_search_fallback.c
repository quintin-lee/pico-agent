#include "services/ai/coding/tools/coding_tools_search_fallback_priv.h"
#include "services/ai/policy/path_gate_priv.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

void
coding_search_fallback_walk(const char*   root_real,
                            const char*   dir_path,
                            const char*   pattern,
                            bool          case_insensitive,
                            bool          multiline,
                            bool          literal,
                            int           search_mode,
                            int           context_lines,
                            int           depth,
                            int           max_results,
                            int*          found,
                            int*          total_matches,
                            bool*         truncated,
                            csilk_json_t* matches,
                            int           spill_fd,
                            size_t        spill_max_bytes,
                            size_t*       spill_bytes,
                            char*         out_spill_path,
                            size_t        out_spill_cap)
{
    (void)out_spill_path;
    (void)out_spill_cap;
    if (depth > 8 || (*found >= max_results && *truncated)) {
        return;
    }
    /* A file target is searched directly; a directory target is walked recursively. */
    struct stat target_st;
    if (lstat(dir_path, &target_st) == 0 && S_ISREG(target_st.st_mode)) {
        search_fallback_search_file(root_real,
                                    dir_path,
                                    pattern,
                                    case_insensitive,
                                    multiline,
                                    literal,
                                    search_mode,
                                    context_lines,
                                    max_results,
                                    found,
                                    total_matches,
                                    truncated,
                                    matches,
                                    spill_fd,
                                    spill_max_bytes,
                                    spill_bytes);
        return;
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (should_skip_dir(ent->d_name)) {
            continue;
        }
        if (*found >= max_results && *truncated) {
            break;
        }
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name) >= (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (lstat(full, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            coding_search_fallback_walk(root_real,
                                        full,
                                        pattern,
                                        case_insensitive,
                                        multiline,
                                        literal,
                                        search_mode,
                                        context_lines,
                                        depth + 1,
                                        max_results,
                                        found,
                                        total_matches,
                                        truncated,
                                        matches,
                                        spill_fd,
                                        spill_max_bytes,
                                        spill_bytes,
                                        out_spill_path,
                                        out_spill_cap);
            continue;
        }
        search_fallback_search_file(root_real,
                                    full,
                                    pattern,
                                    case_insensitive,
                                    multiline,
                                    literal,
                                    search_mode,
                                    context_lines,
                                    max_results,
                                    found,
                                    total_matches,
                                    truncated,
                                    matches,
                                    spill_fd,
                                    spill_max_bytes,
                                    spill_bytes);
    }
    closedir(d);
}
