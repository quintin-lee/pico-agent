/**
 * @file test_files_find_gitignore_units.c
 * @brief Regression tests for the find_files walk fallback's .gitignore stack.
 *
 * The walk fallback (used when rg is unavailable) must honor per-directory
 * .gitignore files for the WHOLE subtree below each directory that owns one.
 * A previous version kept the loaded ignore file in a function local and never
 * passed it to the recursion, so a subdirectory's own .gitignore silently lost
 * effect for its descendants and ignored files leaked into results.
 *
 * The walk path is forced deterministically by clearing PATH so the rg spawn
 * (execvp("rg", ...)) fails with 127 and pico_cli_find_workspace_files falls
 * back to scan_files_walk.
 */
#include "cli/session/coding_session.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
write_text(const char* path, const char* content)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    size_t len = strlen(content);
    assert(fwrite(content, 1, len, fp) == len);
    fclose(fp);
}

static bool
has_file(char** files, size_t n, const char* rel)
{
    for (size_t i = 0; i < n; i++) {
        if (strcmp(files[i], rel) == 0) {
            return true;
        }
    }
    return false;
}

/* Run the finder with PATH cleared (forces the walk fallback) and verify the
 * given relative paths are present/absent in the result set. */
static void
check_walk(const char* ws, bool want_leaf_ignored, bool want_nested_ignored)
{
    char* files[64];
    size_t n = 0;
    for (size_t i = 0; i < 64; i++) {
        files[i] = NULL;
    }
    setenv("PATH", "", 1);
    n = pico_cli_find_workspace_files(ws, "", files, 64);
    /* Restore PATH for the rest of the process. */
    unsetenv("PATH");

    /* Files outside any ignore rule must always be listed. */
    assert(has_file(files, n, "root_kept.txt"));
    assert(has_file(files, n, "sub/kept.txt"));
    /* The sub/.gitignore "*.log" must hide sub/drop.log ... */
    assert(has_file(files, n, "sub/drop.log") == want_leaf_ignored);
    /* ... and, after the fix, also everything under sub/deep/ (the nested
     * .gitignore of sub/ must propagate to its descendants). */
    assert(has_file(files, n, "sub/deep/drop2.log") == want_nested_ignored);
    assert(has_file(files, n, "sub/deep/kept2.txt"));

    for (size_t i = 0; i < n; i++) {
        free(files[i]);
    }
}

int
main(void)
{
    char tmpl[] = "/tmp/pico-files-gi-XXXXXX";
    char* ws = mkdtemp(tmpl);
    assert(ws != NULL);

    char p[PATH_MAX];
#define W(path) snprintf(p, sizeof(p), "%s/" path, ws)

    /* Root level: a root .gitignore hides root-only.log. */
    W(".gitignore");
    write_text(p, "*.rootlog\n");
    W("root_kept.txt");
    write_text(p, "ok\n");
    W("root_only.rootlog");
    write_text(p, "skip\n");

    /* sub/: its own .gitignore hides *.log for its whole subtree. */
    W("sub");
    assert(mkdir(p, 0755) == 0);
    W("sub/.gitignore");
    write_text(p, "*.log\n");
    W("sub/kept.txt");
    write_text(p, "ok\n");
    W("sub/drop.log");
    write_text(p, "skip\n");

    /* sub/deep/: nested directory; after the fix the parent's *.log applies. */
    W("sub/deep");
    assert(mkdir(p, 0755) == 0);
    W("sub/deep/kept2.txt");
    write_text(p, "ok\n");
    W("sub/deep/drop2.log");
    write_text(p, "skip\n");

#undef W

    /* Fixed behavior: leaf AND nested ignores both honored. */
    check_walk(ws, false, false);

    char rm[PATH_MAX + 32];
    snprintf(rm, sizeof(rm), "rm -rf '%s'", ws);
    int rc = system(rm);
    (void)rc;

    printf("ALL files-find gitignore tests PASSED\n");
    return 0;
}