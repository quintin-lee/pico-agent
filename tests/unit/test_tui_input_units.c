/**
 * @file test_tui_input_units.c
 * @brief Direct unit tests for the TUI input-state helpers in
 *        src/cli/tui/coding_tui_state_input.c: @-mention and $-skill token
 *        detection (which drives the completion popups) and single-quoted
 *        shell escaping (used when pasting/expanding tokens into shell
 *        commands). Both are correctness-sensitive: a mis-detected token
 *        triggers wrong popups, and a broken shell escape can corrupt or
 *        inject into a command line.
 */
#include "cli/tui/coding_tui_priv.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
set_input(tui_app_t* app, const char* text, size_t cursor)
{
    /* Release the previous fixture buffer first: repeated calls would
     * otherwise leak under ASan leak detection in CI. */
    free(app->input.data);
    app->input.data = NULL;
    app->input.len = app->input.cap = 0;
    size_t len = strlen(text);
    app->input.cap = len + 1;
    app->input.data = (char*)malloc(app->input.cap);
    assert(app->input.data != NULL);
    memcpy(app->input.data, text, len + 1);
    app->input.len = len;
    app->cursor = cursor;
}

static void
free_input(tui_app_t* app)
{
    free(app->input.data);
    app->input.data = NULL;
    app->input.len = app->input.cap = 0;
}

/* ---- @-mention detection ---- */

static void
test_detect_at_token(void)
{
    tui_app_t app;
    memset(&app, 0, sizeof(app));
    size_t start = 0, end = 0;
    char query[64];

    /* Simple mention at start. */
    set_input(&app, "@fil", 4);
    assert(tui_detect_at_token(&app, &start, &end, query, sizeof(query)));
    assert(start == 0 && end == 4);
    assert(strcmp(query, "fil") == 0);

    /* Mention after a space. */
    set_input(&app, "hello @wor", 10);
    assert(tui_detect_at_token(&app, &start, &end, query, sizeof(query)));
    assert(start == 6 && end == 10);
    assert(strcmp(query, "wor") == 0);

    /* Mention after '(' and '[' and ',' boundaries. */
    set_input(&app, "(@abc", 5);
    assert(tui_detect_at_token(&app, &start, &end, query, sizeof(query)));
    assert(strcmp(query, "abc") == 0);

    /* Mid-word '@' (no boundary before it) is NOT a mention. */
    set_input(&app, "email@host", 10);
    assert(!tui_detect_at_token(&app, &start, &end, query, sizeof(query)));

    /* Cursor at 0: no token. */
    set_input(&app, "@x", 0);
    assert(!tui_detect_at_token(&app, &start, &end, query, sizeof(query)));

    /* No '@' at all. */
    set_input(&app, "plain text", 10);
    assert(!tui_detect_at_token(&app, &start, &end, query, sizeof(query)));

    /* Quote/angle brackets terminate the scan. */
    set_input(&app, "\"@q", 3);
    assert(!tui_detect_at_token(&app, &start, &end, query, sizeof(query)));

    /* Query too large for the buffer is rejected (no overflow). */
    set_input(&app, "@averylongquerystring", 21);
    assert(!tui_detect_at_token(&app, &start, &end, query, 4));

    free_input(&app);
}

/* ---- $-skill token detection ---- */

static void
test_detect_dollar_token(void)
{
    tui_app_t app;
    memset(&app, 0, sizeof(app));
    size_t start = 0, end = 0;
    char query[64];

    set_input(&app, "$sk", 3);
    assert(tui_detect_dollar_token(&app, &start, &end, query, sizeof(query)));
    assert(start == 0 && end == 3);
    assert(strcmp(query, "sk") == 0);

    set_input(&app, "run $com", 8);
    assert(tui_detect_dollar_token(&app, &start, &end, query, sizeof(query)));
    assert(start == 4 && end == 8);
    assert(strcmp(query, "com") == 0);

    /* Mid-word '$' (e.g. a shell variable like a$b) is not a skill token. */
    set_input(&app, "a$b", 3);
    assert(!tui_detect_dollar_token(&app, &start, &end, query, sizeof(query)));

    /* No '$'. */
    set_input(&app, "plain", 5);
    assert(!tui_detect_dollar_token(&app, &start, &end, query, sizeof(query)));

    /* Cursor at 0. */
    set_input(&app, "$x", 0);
    assert(!tui_detect_dollar_token(&app, &start, &end, query, sizeof(query)));

    free_input(&app);
}

/* ---- single-quoted shell escaping ---- */

static void
test_shell_escape_single_quoted(void)
{
    char out[128];

    /* Plain text is wrapped in single quotes. */
    assert(tui_shell_escape_single_quoted("hello", out, sizeof(out)));
    assert(strcmp(out, "'hello'") == 0);

    /* An embedded single quote becomes '\'' (close, escaped quote, reopen). */
    assert(tui_shell_escape_single_quoted("it's", out, sizeof(out)));
    assert(strcmp(out, "'it'\\''s'") == 0);

    /* Empty string still gets the quotes. */
    assert(tui_shell_escape_single_quoted("", out, sizeof(out)));
    assert(strcmp(out, "''") == 0);

    /* Special shell characters are neutralized inside the quotes. */
    assert(tui_shell_escape_single_quoted("a;rm -rf /", out, sizeof(out)));
    assert(strcmp(out, "'a;rm -rf /'") == 0);

    /* Buffer too small: rejected, no overflow. */
    assert(!tui_shell_escape_single_quoted("a very long input string here", out, 8));
    /* cap < 3 rejected. */
    assert(!tui_shell_escape_single_quoted("x", out, 2));
    /* NULL args rejected. */
    assert(!tui_shell_escape_single_quoted(NULL, out, sizeof(out)));
    assert(!tui_shell_escape_single_quoted("x", NULL, sizeof(out)));
}

int
main(void)
{
    test_detect_at_token();
    test_detect_dollar_token();
    test_shell_escape_single_quoted();
    printf("PASS test_tui_input_units\n");
    return 0;
}