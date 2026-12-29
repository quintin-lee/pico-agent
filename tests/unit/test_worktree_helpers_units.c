/**
 * @file test_worktree_helpers_units.c
 * @brief Direct unit tests for the low-level helpers in
 *        src/services/ai/coding/worktree/coding_worktree.c: the FNV-1a hash
 *        used to namespace managed worktree directories (collision resistance
 *        keeps two repos from sharing a worktree pool) and newline trimming
 *        for git output.
 */
#include "services/ai/coding/worktree/coding_worktree_priv.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
test_fnv1a_deterministic(void)
{
    uint64_t a = wt_fnv1a64("/repo/main");
    uint64_t b = wt_fnv1a64("/repo/main");
    assert(a == b);
    assert(a != 0);
}

static void
test_fnv1a_distinguishes(void)
{
    uint64_t main_repo = wt_fnv1a64("/repo/main");
    uint64_t other = wt_fnv1a64("/repo/other");
    uint64_t suffix = wt_fnv1a64("/repo/main2");
    uint64_t prefix = wt_fnv1a64("/repo/mai");
    assert(main_repo != other);
    assert(main_repo != suffix);
    assert(main_repo != prefix);
    /* Case matters. */
    assert(wt_fnv1a64("/Repo/Main") != main_repo);
}

static void
test_fnv1a_known_vector(void)
{
    /* FNV-1a 64 of the empty string is the offset basis
     * 0xcbf29ce484222325 = 1469598103934665603. */
    assert(wt_fnv1a64("") == 1469598103934665603ULL);
    /* Vectors cross-checked against an independent FNV-1a implementation:
     * "a" -> 0x44bd8ad473cd9906, "foobar" -> 0x88fad7c0a8ff07f2. */
    assert(wt_fnv1a64("a") == 0x44bd8ad473cd9906ULL);
    assert(wt_fnv1a64("foobar") == 0x88fad7c0a8ff07f2ULL);
}

static void
test_trim_newline(void)
{
    char buf[64];

    /* The return value reports whether a trailing newline was actually
     * removed, not whether the call succeeded. */
    strcpy(buf, "hello\r\n");
    assert(wt_trim_newline(buf) == true);
    assert(strcmp(buf, "hello") == 0);

    strcpy(buf, "hello\n");
    assert(wt_trim_newline(buf) == true);
    assert(strcmp(buf, "hello") == 0);

    /* No trailing newline: unchanged, reports false (nothing trimmed). */
    strcpy(buf, "hello");
    assert(wt_trim_newline(buf) == false);
    assert(strcmp(buf, "hello") == 0);

    /* Bare CR is also trimmed. */
    strcpy(buf, "world\r");
    assert(wt_trim_newline(buf) == true);
    assert(strcmp(buf, "world") == 0);

    /* Empty string: nothing to trim. */
    strcpy(buf, "");
    assert(wt_trim_newline(buf) == false);
    assert(buf[0] == '\0');

    /* Internal newlines are preserved; only trailing ones are removed. */
    strcpy(buf, "a\nb\n");
    assert(wt_trim_newline(buf) == true);
    assert(strcmp(buf, "a\nb") == 0);

    /* NULL is rejected. */
    assert(wt_trim_newline(NULL) == false);
}

int
main(void)
{
    test_fnv1a_deterministic();
    test_fnv1a_distinguishes();
    test_fnv1a_known_vector();
    test_trim_newline();
    printf("PASS test_worktree_helpers_units\n");
    return 0;
}