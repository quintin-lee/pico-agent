/**
 * @file test_worktree_pure_units.c
 * @brief Direct unit tests for the pure/path-validation helpers in
 *        src/services/ai/coding/worktree/coding_worktree_ops.c: worktree
 *        name validation (the guard that keeps created worktrees inside the
 *        managed directory and away from traversal) and managed-directory
 *        construction. Name validation is a path-traversal boundary, so its
 *        reject cases are security-relevant.
 */
#include "services/ai/coding/worktree/coding_worktree.h"
#include "services/ai/coding/worktree/coding_worktree_priv.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void
test_valid_names(void)
{
    assert(coding_worktree_is_valid_name("feature-x"));
    assert(coding_worktree_is_valid_name("fix_123"));
    assert(coding_worktree_is_valid_name("abc"));
    assert(coding_worktree_is_valid_name("a.b.c"));
    assert(coding_worktree_is_valid_name("A1"));
    /* Exactly 63 chars is allowed. */
    char n63[64];
    memset(n63, 'a', 63);
    n63[63] = '\0';
    assert(coding_worktree_is_valid_name(n63));
}

static void
test_rejected_names(void)
{
    assert(!coding_worktree_is_valid_name(NULL));
    assert(!coding_worktree_is_valid_name(""));
    /* Leading dash/dot are rejected (flag and hidden-file injection). */
    assert(!coding_worktree_is_valid_name("-feature"));
    assert(!coding_worktree_is_valid_name(".hidden"));
    /* Traversal is rejected. */
    assert(!coding_worktree_is_valid_name("a..b"));
    assert(!coding_worktree_is_valid_name(".."));
    /* Path separators and shell metacharacters are rejected. */
    assert(!coding_worktree_is_valid_name("a/b"));
    assert(!coding_worktree_is_valid_name("a\\b"));
    assert(!coding_worktree_is_valid_name("a b"));
    assert(!coding_worktree_is_valid_name("a;b"));
    assert(!coding_worktree_is_valid_name("a$b"));
    assert(!coding_worktree_is_valid_name("a\nb"));
    /* Over-length names are rejected. */
    char n64[65];
    memset(n64, 'a', 64);
    n64[64] = '\0';
    assert(!coding_worktree_is_valid_name(n64));
}

static void
test_build_managed_dir(void)
{
    char out[512];
    /* Managed worktrees live under <pico_home>/worktrees/<repo-hash>/<name>,
     * not under the main repo path. */
    assert(wt_build_managed_dir("/repo/main", "feature-x", out, sizeof(out)) == true);
    assert(strstr(out, "/worktrees/") != NULL);
    assert(strstr(out, "feature-x") != NULL);
    /* The repo hash segment is a fixed-width hex string between the two
     * slashes following /worktrees/. */
    const char* wt = strstr(out, "/worktrees/");
    assert(wt != NULL);
    const char* seg = wt + strlen("/worktrees/");
    size_t seglen = 0;
    while (seg[seglen] && seg[seglen] != '/') seglen++;
    assert(seglen == 12); /* %012llx */
    for (size_t i = 0; i < seglen; i++) {
        char c = seg[i];
        assert((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    }
    /* Same repo + name is deterministic. */
    char out2[512];
    assert(wt_build_managed_dir("/repo/main", "feature-x", out2, sizeof(out2)) == true);
    assert(strcmp(out, out2) == 0);
    /* Different repo hashes to a different directory. */
    assert(wt_build_managed_dir("/repo/other", "feature-x", out2, sizeof(out2)) == true);
    assert(strcmp(out, out2) != 0);

    /* Bad args are rejected without crashing. */
    assert(wt_build_managed_dir("/repo", "x", NULL, 0) == false);
    out[0] = 'X';
    /* A too-small buffer must fail (snprintf truncation) rather than overflow. */
    char tiny[8];
    assert(wt_build_managed_dir("/repo/main", "feature-x", tiny, sizeof(tiny)) == false);
}

static void
test_read_first_line(void)
{
    const char* path = "/tmp/pico-worktree-test-line.txt";
    FILE* f = fopen(path, "w");
    assert(f != NULL);
    fputs("first line\nsecond line\n", f);
    fclose(f);

    char buf[64];
    assert(wt_read_first_line(path, buf, sizeof(buf)) == true);
    assert(strcmp(buf, "first line") == 0);

    /* Truncation to cap: only the first cap-1 chars are read, but the call
     * still succeeds with a non-empty result. */
    assert(wt_read_first_line(path, buf, 6) == true);
    assert(strlen(buf) <= 5);

    /* Missing file / bad args are false, never crash. */
    assert(wt_read_first_line("/tmp/definitely-missing-wt-file", buf, sizeof(buf)) == false);
    assert(wt_read_first_line(NULL, buf, sizeof(buf)) == false);
    assert(wt_read_first_line(path, NULL, 10) == false);
    assert(wt_read_first_line(path, buf, 0) == false);

    /* Empty file: read succeeds at the file level but yields no content,
     * so the helper reports false. */
    f = fopen(path, "w");
    assert(f != NULL);
    fclose(f);
    assert(wt_read_first_line(path, buf, sizeof(buf)) == false);

    unlink(path);
}

int
main(void)
{
    test_valid_names();
    test_rejected_names();
    test_build_managed_dir();
    test_read_first_line();
    printf("PASS test_worktree_pure_units\n");
    return 0;
}