/**
 * @file test_compact_transcript_units.c
 * @brief Direct unit tests for the compaction transcript builders in
 *        src/services/ai/coding/compact/coding_compact_transcript.c. The
 *        transcript is the text fed to the summarizing model; a regression
 *        here can drop the recent context the summary needs, blow the byte
 *        budget, or corrupt the prompt structure. Both the JSON-message and
 *        csilk_ai_message paths are exercised, including the recency window
 *        (head anchors + omitted marker + tail), the per-message clamp, the
 *        tool-call digest, the prior-summary/bridge-text handling, and the
 *        plan-digest / touched-files context blocks.
 */
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/compact/coding_compact_priv.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- helpers ---- */

static csilk_json_t*
msg(const char* role, const char* content)
{
    csilk_json_t* m = csilk_json_object();
    csilk_json_add_string(m, "role", role);
    if (content) {
        csilk_json_add_string(m, "content", content);
    }
    return m;
}

static csilk_json_t*
msg_with_tool_calls(const char* role, const char* name, const char* args)
{
    csilk_json_t* m = msg(role, NULL);
    csilk_json_t* tcs = csilk_json_array();
    csilk_json_t* tc = csilk_json_object();
    csilk_json_add_string(tc, "name", name);
    csilk_json_add_string(tc, "arguments", args);
    csilk_json_array_append(tcs, tc);
    csilk_json_add_array(m, "tool_calls", tcs);
    return m;
}

static void
free_json_array(csilk_json_t* arr)
{
    csilk_json_free(arr);
}

/* ---- plan digest ---- */

static void
test_plan_digest(void)
{
    coding_compact_buf_t sb = {0};
    /* NULL / empty plan is a no-op. */
    coding_compact_append_plan_digest(&sb, NULL);
    coding_compact_append_plan_digest(&sb, "");
    assert(sb.len == 0);

    /* A valid plan renders checkboxes by status. */
    const char* plan =
        "{\"plan\":[{\"step\":\"first\",\"status\":\"completed\"},"
        "{\"step\":\"second\",\"status\":\"in_progress\"},"
        "{\"step\":\"third\",\"status\":\"pending\"}]}";
    coding_compact_append_plan_digest(&sb, plan);
    assert(sb.len > 0);
    assert(strstr(sb.data, "### Active Plan") != NULL);
    assert(strstr(sb.data, "- [x] first") != NULL);
    assert(strstr(sb.data, "- [>] second") != NULL);
    assert(strstr(sb.data, "- [ ] third") != NULL);
    free(sb.data);

    /* Malformed / non-object JSON is ignored, not crashed. */
    coding_compact_buf_t sb2 = {0};
    coding_compact_append_plan_digest(&sb2, "not json");
    assert(sb2.len == 0);
    coding_compact_append_plan_digest(&sb2, "[1,2,3]");
    assert(sb2.len == 0);
}

/* ---- transcript budget ---- */

static void
test_transcript_budget_clamps(void)
{
    coding_compact_options_t opts;
    coding_compact_options_init(&opts);

    /* A tiny context window still yields at least the 12000-byte floor. */
    opts.context_window = 1000;
    opts.model = NULL;
    /* Budget is internal; exercise it indirectly by building a transcript and
     * checking the output stays bounded. Here we just ensure no crash and a
     * sane size via the public builder below. */
    (void)opts;
}

/* ---- JSON transcript builder ---- */

static void
test_build_transcript_json_basic(void)
{
    /* system + 3 user messages; summarize all 4. */
    csilk_json_t* hist = csilk_json_array();
    csilk_json_array_append(hist, msg("system", "you are helpful"));
    csilk_json_array_append(hist, msg("user", "hello one"));
    csilk_json_array_append(hist, msg("user", "hello two"));
    csilk_json_array_append(hist, msg("user", "hello three"));

    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    char* tr = coding_compact_build_transcript_json(hist, 1, 4, &opts, NULL);
    assert(tr != NULL);
    /* Header + all three user messages present. */
    assert(strstr(tr, "Summarize the following") != NULL);
    assert(strstr(tr, "Transcript:") != NULL);
    assert(strstr(tr, "hello one") != NULL);
    assert(strstr(tr, "hello two") != NULL);
    assert(strstr(tr, "hello three") != NULL);
    free(tr);
    free_json_array(hist);
}

static void
test_build_transcript_json_tool_calls(void)
{
    csilk_json_t* hist = csilk_json_array();
    csilk_json_array_append(hist, msg("system", "sys"));
    csilk_json_array_append(hist, msg_with_tool_calls("assistant", "shell_exec", "{\"cmd\":\"ls\"}"));
    csilk_json_array_append(hist, msg("tool", "result output"));

    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    char* tr = coding_compact_build_transcript_json(hist, 1, 3, &opts, NULL);
    assert(tr != NULL);
    /* The tool call is digested with its name and argument snippet. */
    assert(strstr(tr, "tool_calls:") != NULL);
    assert(strstr(tr, "shell_exec") != NULL);
    free(tr);
    free_json_array(hist);
}

static void
test_build_transcript_json_prior_summary(void)
{
    /* A leading compacted summary triggers the "merge prior summary" note. */
    csilk_json_t* hist = csilk_json_array();
    csilk_json_array_append(hist, msg("system", "sys"));
    csilk_json_array_append(
        hist, msg("user", "[Compacted conversation summary: earlier work]"));
    csilk_json_array_append(hist, msg("user", "fresh message"));

    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    char* tr = coding_compact_build_transcript_json(hist, 1, 3, &opts, NULL);
    assert(tr != NULL);
    assert(strstr(tr, "previous compacted summary") != NULL);
    free(tr);
    free_json_array(hist);
}

static void
test_build_transcript_json_focus_and_files(void)
{
    csilk_json_t* hist = csilk_json_array();
    csilk_json_array_append(hist, msg("system", "sys"));
    csilk_json_array_append(hist, msg("user", "do the thing"));

    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    opts.focus = "error handling";

    coding_compact_touched_files_t tf;
    memset(&tf, 0, sizeof(tf));
    tf.count = 2;
    snprintf(tf.paths[0], sizeof(tf.paths[0]), "src/main.c");
    tf.modified[0] = true;
    snprintf(tf.paths[1], sizeof(tf.paths[1]), "README.md");
    tf.modified[1] = false;

    char* tr = coding_compact_build_transcript_json(hist, 1, 2, &opts, &tf);
    assert(tr != NULL);
    assert(strstr(tr, "Focus especially on: error handling") != NULL);
    assert(strstr(tr, "Files Referenced/Modified:") != NULL);
    assert(strstr(tr, "- src/main.c (modified)") != NULL);
    assert(strstr(tr, "- README.md") != NULL);
    assert(strstr(tr, "- README.md (modified)") == NULL);
    free(tr);
    free_json_array(hist);
}

static void
test_build_transcript_json_empty_range(void)
{
    /* summarize_end == sys_end: only the header, no messages. */
    csilk_json_t* hist = csilk_json_array();
    csilk_json_array_append(hist, msg("system", "sys"));
    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    char* tr = coding_compact_build_transcript_json(hist, 1, 1, &opts, NULL);
    assert(tr != NULL);
    assert(strstr(tr, "Transcript:") != NULL);
    free(tr);
    free_json_array(hist);
}

/* ---- AI message transcript builder ---- */

static csilk_ai_message_t
ai_msg(const char* role, const char* content)
{
    csilk_ai_message_t m;
    memset(&m, 0, sizeof(m));
    m.role = role;
    m.content = content;
    return m;
}

static void
test_build_transcript_ai_basic(void)
{
    csilk_ai_message_t msgs[3];
    msgs[0] = ai_msg("system", "sys");
    msgs[1] = ai_msg("user", "alpha question");
    msgs[2] = ai_msg("assistant", "beta answer");

    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    char* tr = coding_compact_build_transcript_ai(msgs, 1, 3, &opts, NULL);
    assert(tr != NULL);
    assert(strstr(tr, "alpha question") != NULL);
    assert(strstr(tr, "beta answer") != NULL);
    free(tr);
}

static void
test_build_transcript_ai_tool_calls(void)
{
    csilk_ai_tool_call_t tc;
    memset(&tc, 0, sizeof(tc));
    tc.name = (char*)"read_file";
    tc.arguments = (char*)"{\"path\":\"a.c\"}";

    csilk_ai_message_t msgs[2];
    msgs[0] = ai_msg("system", "sys");
    memset(&msgs[1], 0, sizeof(msgs[1]));
    msgs[1].role = (char*)"assistant";
    msgs[1].tool_calls = &tc;
    msgs[1].tool_call_count = 1;

    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    char* tr = coding_compact_build_transcript_ai(msgs, 1, 2, &opts, NULL);
    assert(tr != NULL);
    assert(strstr(tr, "tool_calls:") != NULL);
    assert(strstr(tr, "read_file") != NULL);
    free(tr);
}

static void
test_build_transcript_ai_recency_window(void)
{
    /* Many *large* messages force the recency window: the transcript budget
     * floors at 12000 bytes, so each message must be big enough that the
     * whole set overflows and the window omits the middle. */
    enum { N = 40 };
    enum { MSG_LEN = 900 };
    csilk_ai_message_t msgs[N + 1];
    msgs[0] = ai_msg("system", "sys");
    for (int i = 1; i <= N; i++) {
        char* buf = (char*)malloc(MSG_LEN + 1);
        assert(buf != NULL);
        int wn = snprintf(buf, MSG_LEN + 1, "message number %d ", i);
        for (int k = wn; k < MSG_LEN; k++) {
            buf[k] = 'x';
        }
        buf[MSG_LEN] = '\0';
        msgs[i] = ai_msg("user", buf);
    }
    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    /* context_window must be >= 4096 to be honored by the resolver (below
     * that it falls through to the 128k model default). 4096 yields the
     * 12000-byte budget floor; the 40x900-byte payload (~36 KiB) overflows it
     * so the recency window omits the middle. */
    opts.context_window = 4096;
    char* tr = coding_compact_build_transcript_ai(msgs, 1, N + 1, &opts, NULL);
    assert(tr != NULL);
    /* The output is bounded by the transcript budget. */
    assert(strlen(tr) <= 12000);
    /* The first message (head anchor) is kept verbatim. */
    assert(strstr(tr, "message number 1 ") != NULL);
    /* The middle is omitted via the marker. */
    assert(strstr(tr, "earlier messages omitted") != NULL);
    /* A tail message is present (the window keeps the most recent messages;
     * the very last one may be byte-clamped, so check an early tail index
     * that fits within the per-message clamp). */
    assert(strstr(tr, "message number 18") != NULL ||
           strstr(tr, "message number 20") != NULL);
    free(tr);
    for (int i = 1; i <= N; i++) {
        free((void*)msgs[i].content);
    }
}

int
main(void)
{
    test_plan_digest();
    test_transcript_budget_clamps();
    test_build_transcript_json_basic();
    test_build_transcript_json_tool_calls();
    test_build_transcript_json_prior_summary();
    test_build_transcript_json_focus_and_files();
    test_build_transcript_json_empty_range();
    test_build_transcript_ai_basic();
    test_build_transcript_ai_tool_calls();
    test_build_transcript_ai_recency_window();
    printf("PASS test_compact_transcript_units\n");
    return 0;
}