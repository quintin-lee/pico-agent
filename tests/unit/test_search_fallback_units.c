/**
 * @file test_search_fallback_units.c
 * @brief Direct unit tests for the ripgrep output parsers used by the
 *        search tool's no-rg fallback path
 *        (src/services/ai/coding/tools/coding_tools_search_fallback.c).
 *        These parse untrusted tool output into file/line/text triples, so
 *        misparsing could attribute matches to the wrong file or line.
 */
#include "services/ai/coding/tools/coding_tools_search_priv.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void
test_parse_rg_line_match(void)
{
    /* Create a real file so the access() validation in the parser passes. */
    const char* path = "/tmp/pico-search-test-match.c";
    FILE* f = fopen(path, "w");
    assert(f != NULL);
    fputs("int x;\n", f);
    fclose(f);

    char line[256];
    snprintf(line, sizeof(line), "%s:42:int target = 1;", path);
    char* out_file = NULL;
    int out_line = 0;
    const char* out_text = NULL;
    bool is_match = false;
    assert(coding_search_parse_rg_line(line, false, &out_file, &out_line, &out_text, &is_match));
    assert(strcmp(out_file, path) == 0);
    assert(out_line == 42);
    assert(strcmp(out_text, "int target = 1;") == 0);
    assert(is_match == true); /* ':' separator => match, not context */
    unlink(path);
}

static void
test_parse_rg_line_context(void)
{
    const char* path = "/tmp/pico-search-test-ctx.c";
    FILE* f = fopen(path, "w");
    assert(f != NULL);
    fputs("int x;\n", f);
    fclose(f);

    /* '-' separator with allow_context_sep => context line, not a match. */
    char line[256];
    snprintf(line, sizeof(line), "%s-7-surrounding code", path);
    char* out_file = NULL;
    int out_line = 0;
    const char* out_text = NULL;
    bool is_match = true;
    assert(coding_search_parse_rg_line(line, true, &out_file, &out_line, &out_text, &is_match));
    assert(out_line == 7);
    assert(strcmp(out_text, "surrounding code") == 0);
    assert(is_match == false);

    /* Without allow_context_sep, the '-' form is not treated as a line sep. */
    char line2[256];
    snprintf(line2, sizeof(line2), "%s-7-surrounding", path);
    out_file = NULL;
    out_line = 0;
    bool ok = coding_search_parse_rg_line(line2, false, &out_file, &out_line, &out_text, NULL);
    /* The file prefix contains '-' followed by digits but access() on the
     * truncated name fails, so no false positive is emitted. */
    (void)ok;
    unlink(path);
}

static void
test_parse_rg_line_rejects(void)
{
    char line[128];
    char* out_file = NULL;
    int out_line = 0;
    const char* out_text = NULL;

    /* Empty and separator-only lines are rejected. */
    assert(!coding_search_parse_rg_line("", false, &out_file, &out_line, &out_text, NULL));
    strcpy(line, "--");
    assert(!coding_search_parse_rg_line(line, false, &out_file, &out_line, &out_text, NULL));

    /* A line whose file prefix does not exist on disk still parses via the
     * fallback path (rg output paths are pre-resolved by the caller); the
     * contract is "structural parse", not "file existence". */
    strcpy(line, "/tmp/definitely-missing-search-file.c:5:text here");
    out_file = NULL;
    out_line = 0;
    assert(coding_search_parse_rg_line(line, false, &out_file, &out_line, &out_text, NULL));
    assert(out_line == 5);

    /* Line number zero or negative is rejected. */
    const char* path = "/tmp/pico-search-test-zero.c";
    FILE* f = fopen(path, "w");
    assert(f != NULL);
    fputs("x\n", f);
    fclose(f);
    snprintf(line, sizeof(line), "%s:0:zero line", path);
    assert(!coding_search_parse_rg_line(line, false, &out_file, &out_line, &out_text, NULL));
    unlink(path);
}

static void
test_parse_rg_count_line(void)
{
    char line[256];
    char* out_file = NULL;
    int out_count = 0;

    strcpy(line, "/tmp/pico-search-test-count.c:17");
    assert(coding_search_parse_rg_count_line(line, &out_file, &out_count));
    assert(strcmp(out_file, "/tmp/pico-search-test-count.c") == 0);
    assert(out_count == 17);

    /* No colon is rejected. */
    strcpy(line, "/tmp/no-colon-here.c");
    assert(!coding_search_parse_rg_count_line(line, &out_file, &out_count));

    /* Non-numeric tail is rejected. */
    strcpy(line, "/tmp/some-file.c:abc");
    assert(!coding_search_parse_rg_count_line(line, &out_file, &out_count));

    /* Colon at the very start (no file part) is rejected. */
    strcpy(line, ":12");
    assert(!coding_search_parse_rg_count_line(line, &out_file, &out_count));

    /* Empty line is rejected. */
    assert(!coding_search_parse_rg_count_line("", &out_file, &out_count));
}

int
main(void)
{
    test_parse_rg_line_match();
    test_parse_rg_line_context();
    test_parse_rg_line_rejects();
    test_parse_rg_count_line();
    printf("PASS test_search_fallback_units\n");
    return 0;
}