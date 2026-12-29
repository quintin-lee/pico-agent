/**
 * @file test_memories_units.c
 * @brief Direct unit tests for the pure helpers in the memories subsystem
 *        (src/services/ai/coding/context/coding_memories*.c): text
 *        normalization (lowercase + whitespace collapse, used for dedup keys)
 *        and workspace-key canonicalization (realpath + worktree main-repo
 *        resolution, which scopes memories to the right project).
 */
#include "services/ai/coding/context/coding_memories_priv.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
test_normalize_text(void)
{
    char out[128];

    /* Lowercases and collapses internal whitespace runs to a single space. */
    coding_memories_priv_normalize_text("  Hello   WORLD  ", out, sizeof(out));
    assert(strcmp(out, "hello world") == 0);

    /* Tabs/newlines collapse too. */
    coding_memories_priv_normalize_text("a\t\tb\n\nc", out, sizeof(out));
    assert(strcmp(out, "a b c") == 0);

    /* Leading/trailing whitespace is trimmed. */
    coding_memories_priv_normalize_text("\n\n  spaced  \n\n", out, sizeof(out));
    assert(strcmp(out, "spaced") == 0);

    /* Empty / whitespace-only input yields empty. */
    coding_memories_priv_normalize_text("", out, sizeof(out));
    assert(out[0] == '\0');
    coding_memories_priv_normalize_text("   \t \n ", out, sizeof(out));
    assert(out[0] == '\0');

    /* NULL source yields empty, not a crash. */
    coding_memories_priv_normalize_text(NULL, out, sizeof(out));
    assert(out[0] == '\0');

    /* NULL / zero-cap destination is a safe no-op. */
    coding_memories_priv_normalize_text("x", NULL, 10);
    coding_memories_priv_normalize_text("x", out, 0);

    /* Truncation respects the cap (NUL-terminated, never overflows). */
    char big_in[300];
    memset(big_in, 'a', sizeof(big_in) - 1);
    big_in[sizeof(big_in) - 1] = '\0';
    char small[16];
    coding_memories_priv_normalize_text(big_in, small, sizeof(small));
    assert(strlen(small) < sizeof(small));
}

static void
test_canonical_ws_key(void)
{
    char key[512];

    /* NULL / empty workspace root yields empty key. */
    coding_memories_priv_canonical_ws_key(NULL, key, sizeof(key));
    assert(key[0] == '\0');
    coding_memories_priv_canonical_ws_key("", key, sizeof(key));
    assert(key[0] == '\0');

    /* NULL / zero-cap output is a safe no-op. */
    coding_memories_priv_canonical_ws_key("/tmp", NULL, 0);

    /* An existing directory canonicalizes to an absolute path. */
    char tmpdir[] = "/tmp/pico-mem-ws-XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);
    coding_memories_priv_canonical_ws_key(tmpdir, key, sizeof(key));
    assert(key[0] == '/');           /* resolved to absolute */
    assert(strstr(key, "pico-mem-ws") != NULL);
    /* Idempotent: resolving again yields the same key. */
    char key2[512];
    coding_memories_priv_canonical_ws_key(key, key2, sizeof(key2));
    assert(strcmp(key, key2) == 0);
    rmdir(tmpdir);

    /* A non-existent path falls back to the input string. */
    coding_memories_priv_canonical_ws_key("/nonexistent/pico/ws", key, sizeof(key));
    assert(strcmp(key, "/nonexistent/pico/ws") == 0);
}

int
main(void)
{
    test_normalize_text();
    test_canonical_ws_key();
    printf("PASS test_memories_units\n");
    return 0;
}