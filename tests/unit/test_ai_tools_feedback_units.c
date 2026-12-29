/**
 * @file test_ai_tools_feedback_units.c
 * @brief Direct unit tests for unknown-tool suggestions and not-found path feedback.
 */
#include "csilk/csilk.h"
#include "services/ai/tools/tool_feedback.h"
#include "services/ai/tools/tool_feedback_priv.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
test_levenshtein_and_name_score(void)
{
    assert(ai_tool_feedback_levenshtein_ci(NULL, NULL, 3) == 0);
    assert(ai_tool_feedback_levenshtein_ci(NULL, "abc", 2) == 3);
    assert(ai_tool_feedback_levenshtein_ci("abc", NULL, 2) == 3);
    assert(ai_tool_feedback_levenshtein_ci("ABC", "abc", 3) == 0);
    assert(ai_tool_feedback_levenshtein_ci("kitten", "sitting", 3) == 3);
    assert(ai_tool_feedback_levenshtein_ci("abc", "xyz", 1) == 2);
    assert(ai_tool_feedback_levenshtein_ci("a", "b", 0) == 1);

    assert(ai_tool_feedback_name_score(NULL, "read_file") == -1);
    assert(ai_tool_feedback_name_score("read_file", NULL) == -1);
    assert(ai_tool_feedback_name_score("", "read_file") == -1);
    assert(ai_tool_feedback_name_score("read_file", "read_file") == -1);
    assert(ai_tool_feedback_name_score("read_file", "READ_FILE") == 0);
    assert(ai_tool_feedback_name_score("read_file", "read_file_extra") == 1);
    assert(ai_tool_feedback_name_score("read_file", "read") == 1);
    assert(ai_tool_feedback_name_score("file", "read_file") == 2);
    assert(ai_tool_feedback_name_score("abcdef", "abqdef") == 11);
    assert(ai_tool_feedback_name_score("abcdef", "ABQDEF") == 11);
    assert(ai_tool_feedback_name_score("abcdef", "zzzzzz") == -1);
    printf("[PASS] bounded case-insensitive Levenshtein and tool name scoring tiers\n");
}

static void
test_unknown_tool_messages(void)
{
    const char* names[] = {"read_file", "write_file", "web_search"};
    char* msg = ai_tool_feedback_unknown_tool("reed_file", names, 3);
    assert(msg != NULL);
    assert(strcmp(msg,
                  "unknown tool: 'reed_file' (did you mean 'read_file'? "
                  "Re-invoke with a registered tool name)") == 0);
    free(msg);

    msg = ai_tool_feedback_unknown_tool("web_serch", names, 3);
    assert(msg != NULL && strstr(msg, "did you mean 'web_search'?") != NULL);
    free(msg);

    msg = ai_tool_feedback_unknown_tool("read_file", names, 3);
    assert(msg != NULL && strcmp(msg, "unknown tool: 'read_file'") == 0);
    free(msg);

    msg = ai_tool_feedback_unknown_tool(NULL, names, 3);
    assert(msg != NULL && strcmp(msg, "unknown tool: '(empty)'") == 0);
    free(msg);

    msg = ai_tool_feedback_unknown_tool("", names, 3);
    assert(msg != NULL && strcmp(msg, "unknown tool: '(empty)'") == 0);
    free(msg);

    msg = ai_tool_feedback_unknown_tool("reed_file", NULL, 0);
    assert(msg != NULL && strcmp(msg, "unknown tool: 'reed_file'") == 0);
    free(msg);

    char* json = ai_tool_feedback_unknown_tool_json("no_such_tool_xyz");
    assert(json != NULL);
    csilk_json_t* parsed = csilk_json_parse(json);
    assert(parsed != NULL && csilk_json_is_object(parsed));
    const char* err = csilk_json_get_string(parsed, "error");
    assert(err != NULL && strstr(err, "unknown tool: 'no_such_tool_xyz'") != NULL);
    csilk_json_free(parsed);
    free(json);
    printf("[PASS] unknown tool messages, suggestions and JSON error payload\n");
}

static void
test_path_suggestions(void)
{
    char tmpl[] = "/tmp/pico-test-feedback-XXXXXX";
    char* dir = mkdtemp(tmpl);
    assert(dir != NULL);

    char path[512];
    snprintf(path, sizeof(path), "%s/alpha.txt", dir);
    FILE* f = fopen(path, "w");
    assert(f != NULL);
    fputs("alpha", f);
    fclose(f);
    snprintf(path, sizeof(path), "%s/beta.txt", dir);
    f = fopen(path, "w");
    assert(f != NULL);
    fputs("beta", f);
    fclose(f);

    char out[512];
    memset(out, 'x', sizeof(out));
    size_t n = ai_tool_feedback_suggest_paths(dir, "alpha.tx", out, sizeof(out), 3);
    assert(n >= 1);
    assert(strstr(out, "alpha.txt") != NULL);

    n = ai_tool_feedback_suggest_paths(dir, "zzzzzzzzzzzz.txt", out, sizeof(out), 3);
    assert(n == 0);
    assert(out[0] == '\0');

    assert(ai_tool_feedback_suggest_paths(dir, NULL, out, sizeof(out), 3) == 0);
    assert(out[0] == '\0');
    assert(ai_tool_feedback_suggest_paths(NULL, "alpha.tx", out, sizeof(out), 3) == 0);

    char* msg = ai_tool_feedback_path_not_found(dir, "alpha.tx", "File not found");
    assert(msg != NULL);
    assert(strncmp(msg, "File not found: 'alpha.tx'", 26) == 0);
    assert(strstr(msg, "did you mean:") != NULL);
    assert(strstr(msg, "alpha.txt") != NULL);
    assert(strstr(msg, "Verify with list_dir or search_files before retrying") != NULL);
    free(msg);

    msg = ai_tool_feedback_path_not_found(dir, "zzzzzzzzzzzz.txt", NULL);
    assert(msg != NULL);
    assert(strcmp(msg,
                  "path does not exist: 'zzzzzzzzzzzz.txt' "
                  "(verify the path with list_dir or search_files before retrying)") == 0);
    free(msg);

    msg = ai_tool_feedback_path_not_found(NULL, NULL, NULL);
    assert(msg != NULL && strncmp(msg, "path does not exist: '.'", 24) == 0);
    free(msg);

    snprintf(path, sizeof(path), "%s/alpha.txt", dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/beta.txt", dir);
    unlink(path);
    rmdir(dir);
    printf("[PASS] path suggestions, empty fallback and not-found message formatting\n");
}

int
main(void)
{
    test_levenshtein_and_name_score();
    test_unknown_tool_messages();
    test_path_suggestions();
    printf("ALL ai-tools-feedback tests PASSED\n");
    return 0;
}
