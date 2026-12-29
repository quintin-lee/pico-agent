/**
 * @file test_compact_split_units.c
 * @brief Direct unit tests for the compaction split-point decision in
 *        src/services/ai/coding/compact/coding_compact_split.c. The split
 *        point decides which history messages survive compaction; getting it
 *        wrong drops context the model still needs or keeps messages that
 *        orphan a tool_call from its tool result. These tests exercise the
 *        JSON-message path (the one used by the session store).
 */
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/compact/coding_compact_priv.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static csilk_json_t* msg(const char* role, const char* content, bool with_tool_calls)
{
    csilk_json_t* m = csilk_json_object();
    csilk_json_add_string(m, "role", role);
    if (content) {
        csilk_json_add_string(m, "content", content);
    }
    if (with_tool_calls) {
        csilk_json_t* tcs = csilk_json_array();
        csilk_json_t* tc = csilk_json_object();
        csilk_json_add_string(tc, "name", "shell_exec");
        csilk_json_add_string(tc, "arguments", "{}");
        csilk_json_array_append(tcs, tc);
        csilk_json_add_array(m, "tool_calls", tcs);
    }
    return m;
}

static csilk_json_t* simple_msg(const char* role, const char* content)
{
    return msg(role, content, false);
}

/* Build an array of n messages: 1 system + (n-1) user messages. */
static csilk_json_t*
history(size_t n)
{
    csilk_json_t* hist = csilk_json_array();
    csilk_json_array_append(hist, simple_msg("system", "system prompt"));
    for (size_t i = 1; i < n; i++) {
        csilk_json_array_append(hist, simple_msg("user", "message body number xx"));
    }
    return hist;
}

static void
test_split_noop_when_below_keep_min(void)
{
    /* 1 system + 2 user = 3 messages; keep_min defaults to 4, and the
     * manual trigger with non_sys < 2 is a no-op -> split stays at sys_end. */
    csilk_json_t* hist = history(3);
    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    size_t split = coding_compact_compute_split_json(hist, 3, 1, 100, &opts);
    assert(split == 1);
    csilk_json_free(hist);
}

static void
test_split_keeps_recent_messages(void)
{
    /* 1 system + 10 user; tokens far below budget -> keep_min (4) recent
     * messages survive, split lands at n - keep_min. */
    csilk_json_t* hist = history(11);
    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    opts.trigger = CODING_COMPACT_TRIGGER_MANUAL;
    size_t split = coding_compact_compute_split_json(hist, 11, 1, 100, &opts);
    assert(split == 11 - 4);
    csilk_json_free(hist);
}

static void
test_split_overflow_keeps_minimum(void)
{
    /* Overflow trigger with only 2 non-system messages still compacts down
     * to keep_min = 1 (emergency shrink). */
    csilk_json_t* hist = history(3);
    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    opts.trigger = CODING_COMPACT_TRIGGER_OVERFLOW;
    size_t split = coding_compact_compute_split_json(hist, 3, 1, 100000, &opts);
    /* keep_min shrinks to 1 -> split at n - 1. */
    assert(split == 2);
    csilk_json_free(hist);
}

static void
test_split_never_orphans_tool_results(void)
{
    /* Layout: system, user, assistant(with tool_calls), tool, user, user.
     * A split landing between the assistant tool_call and its tool result
     * would corrupt the conversation; the split must advance past tool
     * messages and not stop right before one. */
    csilk_json_t* hist = csilk_json_array();
    csilk_json_array_append(hist, simple_msg("system", "sys"));
    csilk_json_array_append(hist, simple_msg("user", "first"));
    csilk_json_array_append(hist, msg("assistant", NULL, true)); /* tool_calls */
    csilk_json_array_append(hist, simple_msg("tool", "result"));
    csilk_json_array_append(hist, simple_msg("user", "later one"));
    csilk_json_array_append(hist, simple_msg("user", "later two"));
    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    opts.trigger = CODING_COMPACT_TRIGGER_OVERFLOW;
    size_t n = 6;
    size_t split = coding_compact_compute_split_json(hist, n, 1, 100000, &opts);
    /* The split must never point AT a tool message, and must not separate a
     * tool_calls message from its tool result. */
    if (split > 1 && split < n) {
        const csilk_json_t* at_split = csilk_json_array_get(hist, split);
        const char* role = csilk_json_get_string(at_split, "role");
        assert(role == NULL || strcmp(role, "tool") != 0);
        /* If the message before the split has tool_calls, the split cannot
         * be immediately after it while a tool result follows later. */
        const csilk_json_t* prev = csilk_json_array_get(hist, split - 1);
        const csilk_json_t* tcs = csilk_json_get_array(prev, "tool_calls");
        if (tcs && csilk_json_is_array(tcs) && csilk_json_array_size(tcs) > 0) {
            /* prev has tool_calls: the tool result must be kept with it,
             * i.e. split must be <= index of the assistant message or >=
             * after the tool result. */
            bool tool_follows = false;
            for (size_t i = split; i < n; i++) {
                const char* r = csilk_json_get_string(csilk_json_array_get(hist, i), "role");
                if (r && strcmp(r, "tool") == 0) {
                    tool_follows = true;
                    break;
                }
            }
            assert(!tool_follows);
        }
    }
    csilk_json_free(hist);
}

static void
test_split_empty_and_degenerate(void)
{
    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    /* n <= sys_end: no-op. */
    assert(coding_compact_compute_split_json(NULL, 1, 1, 0, &opts) == 1);
    assert(coding_compact_compute_split_json(NULL, 0, 0, 0, &opts) == 0);
    /* NULL opts: defaults apply, no crash. */
    csilk_json_t* hist = history(6);
    size_t split = coding_compact_compute_split_json(hist, 6, 1, 50, NULL);
    assert(split >= 1 && split <= 6);
    csilk_json_free(hist);
}

static void
test_split_respects_token_budget(void)
{
    /* Tiny keep_recent_tokens budget: the budget-driven backward scan keeps
     * only the keep_min floor, then the overflow shrink loop (kept_tok >
     * budget*2) trims down to hard_min=2 recent messages. */
    csilk_json_t* hist = history(20);
    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    opts.trigger = CODING_COMPACT_TRIGGER_MANUAL;
    opts.keep_recent_tokens = 10; /* far below any message's tokens */
    size_t split = coding_compact_compute_split_json(hist, 20, 1, 100000, &opts);
    assert(split == 18); /* 2 recent messages kept (hard_min floor) */
    csilk_json_free(hist);

    /* A generous budget keeps more recent messages (split closer to n). */
    hist = history(20);
    opts.keep_recent_tokens = 100000;
    split = coding_compact_compute_split_json(hist, 20, 1, 50, &opts);
    assert(split == 16); /* keep_min=4 recent messages kept */
    csilk_json_free(hist);

    /* Overflow trigger with a tiny budget keeps the absolute minimum (1). */
    hist = history(20);
    opts.keep_recent_tokens = 10;
    opts.trigger = CODING_COMPACT_TRIGGER_OVERFLOW;
    split = coding_compact_compute_split_json(hist, 20, 1, 100000, &opts);
    assert(split == 19); /* hard_min=1 for overflow */
    csilk_json_free(hist);
}

int
main(void)
{
    test_split_noop_when_below_keep_min();
    test_split_keeps_recent_messages();
    test_split_overflow_keeps_minimum();
    test_split_never_orphans_tool_results();
    test_split_empty_and_degenerate();
    test_split_respects_token_budget();
    printf("PASS test_compact_split_units\n");
    return 0;
}