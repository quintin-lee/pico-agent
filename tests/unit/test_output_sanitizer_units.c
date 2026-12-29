/**
 * @file test_output_sanitizer_units.c
 * @brief Direct unit tests for the tool-output sanitizer in
 *        src/services/ai/coding/context/coding_output_sanitizer.c. Tool
 *        output fed back into the model context is untrusted and can be
 *        enormous; the sanitizer normalizes ANSI/CR noise, keeps important
 *        lines (errors/failures), folds repetitive runs, and hard-bounds the
 *        result to a byte budget so a single tool call cannot blow the
 *        context window. These tests pin the budget and folding contract.
 */
#include "services/ai/coding/context/coding_output_sanitizer.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_passthrough_small(void)
{
    size_t out_len = 0;
    /* Input at or below the flat limit (2048) and within budget is copied
     * verbatim. */
    const char* small = "hello world\nline two\n";
    char* out = coding_output_sanitize(small, strlen(small), 4096, &out_len);
    assert(out != NULL);
    assert(out_len == strlen(small));
    assert(strcmp(out, small) == 0);
    free(out);
}

static void
test_empty_and_null(void)
{
    size_t out_len = 12345;
    char* out = coding_output_sanitize(NULL, 0, 4096, &out_len);
    assert(out != NULL);
    assert(out_len == 0);
    assert(out[0] == '\0');
    free(out);

    out = coding_output_sanitize("", 0, 4096, &out_len);
    assert(out != NULL && out_len == 0);
    free(out);
}

static void
test_ansi_and_cr_normalized(void)
{
    /* ANSI CSI escape and CRLF are stripped/normalized when folding kicks in.
     * Force the normalize path by exceeding the flat limit. */
    size_t cap = 32768;
    char* big = (char*)malloc(cap);
    assert(big != NULL);
    size_t pos = 0;
    int w = snprintf(big + pos, cap - pos, "\x1b[31mERROR:\x1b[0m red text\r\n");
    assert(w > 0);
    pos += (size_t)w;
    for (int i = 0; i < 300; i++) {
        w = snprintf(big + pos, cap - pos, "filler line number %d to push past flat limit\n", i);
        assert(w > 0 && (size_t)w < cap - pos);
        pos += (size_t)w;
    }
    size_t out_len = 0;
    char* out = coding_output_sanitize(big, pos, 8192, &out_len);
    assert(out != NULL);
    /* The raw ANSI escape byte (0x1b) must not survive. */
    assert(memchr(out, 0x1b, out_len) == NULL);
    /* The important ERROR line is preserved. */
    assert(strstr(out, "ERROR:") != NULL);
    free(out);
    free(big);
}

static void
test_important_line_preserved_when_folding(void)
{
    /* A large body of noise plus one important line: folding must keep the
     * important line even though the surroundings are dropped. */
    size_t cap = 32768;
    char* big = (char*)malloc(cap);
    assert(big != NULL);
    size_t pos = 0;
    int w;
    for (int i = 0; i < 400; i++) {
        w = snprintf(big + pos, cap - pos, "noise filler line %d\n", i);
        assert(w > 0 && (size_t)w < cap - pos);
        pos += (size_t)w;
    }
    w = snprintf(big + pos, cap - pos, "FATAL: something broke here\n");
    assert(w > 0);
    pos += (size_t)w;
    for (int i = 0; i < 400; i++) {
        w = snprintf(big + pos, cap - pos, "more noise line %d\n", i);
        assert(w > 0 && (size_t)w < cap - pos);
        pos += (size_t)w;
    }
    size_t out_len = 0;
    char* out = coding_output_sanitize(big, pos, 4096, &out_len);
    assert(out != NULL);
    assert(strstr(out, "FATAL: something broke here") != NULL);
    assert(out_len <= 4096);
    free(out);
    free(big);
}

static void
test_repeated_lines_collapsed(void)
{
    /* 50 identical lines collapse to the line plus a "repeated N times"
     * marker instead of bloating the output. */
    size_t cap = 16384;
    char* big = (char*)malloc(cap);
    assert(big != NULL);
    size_t pos = 0;
    int w;
    /* 200 identical lines (~4.8 KiB) exceed the 2048-byte flat limit so the
     * folding path engages and collapses the run. */
    for (int i = 0; i < 200; i++) {
        w = snprintf(big + pos, cap - pos, "identical repeated line\n");
        assert(w > 0 && (size_t)w < cap - pos);
        pos += (size_t)w;
    }
    size_t out_len = 0;
    char* out = coding_output_sanitize(big, pos, 4096, &out_len);
    assert(out != NULL);
    /* The collapse marker "... [line repeated N times total]" appears exactly
     * once. Search for the bracketed form so the word "repeated" inside the
     * input line itself is not double-counted. */
    const char* marker = strstr(out, "[line repeated");
    assert(marker != NULL);
    assert(strstr(marker + 1, "[line repeated") == NULL);
    free(out);
    free(big);
}

static void
test_budget_hard_bound(void)
{
    /* Output never exceeds the requested budget, even for huge input. */
    size_t cap = 262144;
    char* big = (char*)malloc(cap);
    assert(big != NULL);
    size_t pos = 0;
    int w;
    for (int i = 0; i < 2000; i++) {
        w = snprintf(big + pos, cap - pos,
                     "verbose output line with some content %d abcdefghij\n", i);
        assert(w > 0 && (size_t)w < cap - pos);
        pos += (size_t)w;
    }
    size_t budget = 1024;
    size_t out_len = 0;
    char* out = coding_output_sanitize(big, pos, budget, &out_len);
    assert(out != NULL);
    /* hard_bound floors tiny budgets at 128. The head/tail truncation path
     * inserts an omission marker (~60 bytes) on top of the head+tail budget,
     * so allow a small marker allowance over the budget. */
    size_t max_allowed = (budget > 128 ? budget : 128) + 128;
    assert(out_len <= max_allowed);
    free(out);
    free(big);
}

static void
test_zero_budget_uses_default(void)
{
    /* budget==0 falls back to the 40 KiB default; a small input still passes
     * through unchanged. */
    const char* small = "tiny output\n";
    size_t out_len = 0;
    char* out = coding_output_sanitize(small, strlen(small), 0, &out_len);
    assert(out != NULL);
    assert(strcmp(out, small) == 0);
    free(out);
}

static void
test_failure_variant_marker(void)
{
    /* Small outputs (<512 bytes) pass through verbatim with no annotation. */
    const char* small = "ERROR: build failed\n";
    size_t out_len = 0;
    char* out = coding_output_sanitize_failure(
        small, strlen(small), 4096, true, "abc123def4567890", &out_len);
    assert(out != NULL);
    assert(strcmp(out, small) == 0); /* verbatim, no banner */
    free(out);

    /* A large failure log with many pre-failure steps gets a banner that
     * references the artifact id so the model can read the full log. */
    size_t cap = 65536;
    char* big = (char*)malloc(cap);
    assert(big != NULL);
    size_t pos = 0;
    int w;
    for (int i = 0; i < 20; i++) {
        w = snprintf(big + pos, cap - pos, "[build] compiling step %d of the project\n", i);
        assert(w > 0 && (size_t)w < cap - pos);
        pos += (size_t)w;
    }
    for (int i = 0; i < 6; i++) {
        w = snprintf(big + pos, cap - pos, "warning: unused variable %d\n", i);
        assert(w > 0 && (size_t)w < cap - pos);
        pos += (size_t)w;
    }
    w = snprintf(big + pos, cap - pos, "error: compilation failed at line 999\n");
    assert(w > 0);
    pos += (size_t)w;
    out = coding_output_sanitize_failure(big, pos, 8192, true, "abc123def4567890", &out_len);
    assert(out != NULL);
    assert(out_len > 0);
    assert(strstr(out, "abc123def4567890") != NULL);
    free(out);
    free(big);

    /* A non-failure success output is sanitized without the failure banner. */
    const char* ok = "test result: ok. 5 passed;\n";
    out = coding_output_sanitize_failure(ok, strlen(ok), 4096, false, NULL, &out_len);
    assert(out != NULL);
    free(out);
}

int
main(void)
{
    test_passthrough_small();
    test_empty_and_null();
    test_ansi_and_cr_normalized();
    test_important_line_preserved_when_folding();
    test_repeated_lines_collapsed();
    test_budget_hard_bound();
    test_zero_budget_uses_default();
    test_failure_variant_marker();
    printf("PASS test_output_sanitizer_units\n");
    return 0;
}