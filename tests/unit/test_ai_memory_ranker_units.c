/**
 * @file test_ai_memory_ranker_units.c
 * @brief Direct unit tests for memory tokenization, lexical scoring, decay priors and expiry parsing.
 */
#include "services/ai/memory/memory_ranker.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static void
assert_has_token(const mem_query_token_t* toks, size_t count, const char* needle)
{
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(toks[i].tok, needle) == 0) {
            return;
        }
    }
    fprintf(stderr, "missing token: %s\n", needle);
    assert(false);
}

static void
test_tokenize_and_domain_tokens(void)
{
    mem_query_token_t toks[MEM_MAX_QUERY_TOKENS];
    size_t cnt = 0;
    ai_memory_tokenize("Calculate quarterly revenue for Acme Corp", toks, &cnt);
    assert(cnt == 4);
    assert(strcmp(toks[0].tok, "quarterly") == 0);
    assert(strcmp(toks[1].tok, "revenue") == 0);
    assert(strcmp(toks[2].tok, "acme") == 0);
    assert(strcmp(toks[3].tok, "corp") == 0);

    cnt = 0;
    ai_memory_tokenize("Revenue revenue REVENUE", toks, &cnt);
    assert(cnt == 1 && strcmp(toks[0].tok, "revenue") == 0);

    cnt = 0;
    ai_memory_tokenize("a bb ccc", toks, &cnt);
    assert(cnt == 2);
    assert(strcmp(toks[0].tok, "bb") == 0);
    assert(strcmp(toks[1].tok, "ccc") == 0);

    cnt = 0;
    ai_memory_tokenize(NULL, toks, &cnt);
    ai_memory_tokenize("", toks, &cnt);
    assert(cnt == 0);
    ai_memory_tokenize("quarterly", NULL, &cnt);
    ai_memory_tokenize("quarterly", toks, NULL);

    cnt = 0;
    ai_memory_tokenize("你好世界", toks, &cnt);
    assert(cnt == 5);
    assert_has_token(toks, cnt, "你好");
    assert_has_token(toks, cnt, "好世");
    assert_has_token(toks, cnt, "世界");
    assert_has_token(toks, cnt, "你好世");
    assert_has_token(toks, cnt, "好世界");

    char hint[64];
    ai_memory_normalize_page_hint(NULL, hint, sizeof(hint));
    assert(hint[0] == '\0');
    ai_memory_normalize_page_hint("im_chat", hint, sizeof(hint));
    assert(hint[0] == '\0');
    ai_memory_normalize_page_hint("workflow_report", hint, sizeof(hint));
    assert(hint[0] == '\0');
    ai_memory_normalize_page_hint("/detail/42", hint, sizeof(hint));
    assert(hint[0] == '\0');
    ai_memory_normalize_page_hint("portfolio/report", hint, sizeof(hint));
    assert(strcmp(hint, "portfolio/report") == 0);
    ai_memory_normalize_page_hint("ignored", NULL, 0);

    cnt = 0;
    ai_memory_tokenize("revenue", toks, &cnt);
    assert(cnt == 1);
    ai_memory_append_domain_tokens("revenue", "portfolio/report", toks, &cnt);
    assert(cnt == 3);
    assert_has_token(toks, cnt, "portfolio");
    assert_has_token(toks, cnt, "report");
    printf("[PASS] memory tokenization, UTF-8 n-grams, page hints and domain tokens\n");
}

static void
test_should_skip_and_overlap(void)
{
    assert(ai_memory_should_skip_vector("hello", 5, 5));
    assert(ai_memory_should_skip_vector("  THANKS ", 10, 5));
    assert(ai_memory_should_skip_vector("hi", 5, 5));
    assert(ai_memory_should_skip_vector("...", 5, 5));
    assert(ai_memory_should_skip_vector(NULL, 5, 5));
    assert(ai_memory_should_skip_vector("", 5, 5));
    assert(ai_memory_should_skip_vector("what is inflation", 4, 5));
    assert(!ai_memory_should_skip_vector("  what is inflation", 5, 5));
    assert(!ai_memory_should_skip_vector("你好", 5, 5));

    assert(fabs(ai_memory_lexical_overlap("quarterly revenue growth", "revenue growth report") -
                0.6666666666666666) < 1e-9);
    assert(fabs(ai_memory_lexical_overlap("revenue growth", "revenue growth") - 1.0) < 1e-9);
    assert(ai_memory_lexical_overlap("alpha beta", "gamma delta") == 0.0);
    assert(ai_memory_lexical_overlap(NULL, "revenue") == 0.0);
    assert(ai_memory_lexical_overlap("", "revenue") == 0.0);
    printf("[PASS] vector short-circuit and lexical overlap (Dice)\n");
}

static void
test_dates_and_decay(void)
{
    assert(ai_memory_days_since("2000-01-01") > 9000);
    assert(ai_memory_days_since("2999-01-01") == 0);
    assert(ai_memory_days_since("x") == 0);
    assert(ai_memory_days_since("2020-13-01") == 0);
    assert(ai_memory_days_since(NULL) == 0);
    assert(ai_memory_days_since_activity(NULL, NULL, NULL) == 0);

    int d2020 = ai_memory_days_since("2020-01-01");
    int d2000 = ai_memory_days_since("2000-01-01");
    int d_activity = ai_memory_days_since_activity("2000-01-01", "2020-01-01 00:00:00", "bad");
    assert(d_activity <= d2020);
    assert(d_activity < d2000);

    assert(ai_memory_effective_age_days(0, 100) == 0.0);
    assert(ai_memory_effective_age_days(-5, 100) == 0.0);
    assert(fabs(ai_memory_effective_age_days(100, 0) - 100.0) < 1e-9);
    double age5 = ai_memory_effective_age_days(100, 5);
    double age20 = ai_memory_effective_age_days(100, 20);
    assert(age5 < 100.0 && age20 < age5 && age20 > 0.0);

    assert(ai_memory_decay_prior(NULL, 0, 0) == 0);
    assert(ai_memory_decay_prior("fact", 0, 0) == 8);
    assert(ai_memory_decay_prior("preference", 0, 0) == 0);
    assert(ai_memory_decay_prior(NULL, 100000, 0) == -4);
    assert(ai_memory_decay_prior("fact", 100000, 0) == -14);
    assert(ai_memory_decay_prior("preference", 100000, 0) == -10);
    assert(ai_memory_decay_prior("fact", 60, 0) < ai_memory_decay_prior(NULL, 60, 0));

    assert(ai_memory_parse_expires_ts(NULL) == 0);
    assert(ai_memory_parse_expires_ts("bad") == 0);
    assert(ai_memory_parse_expires_ts("2027-01") == 0);
    int64_t exp_a = ai_memory_parse_expires_ts("2027-01-02");
    int64_t exp_b = ai_memory_parse_expires_ts("2027-01-02T10:00:00Z");
    assert(exp_a > 0 && exp_a == exp_b);
    printf("[PASS] activity dates, effective age, decay priors and expiry parsing\n");
}

static void
test_idf_and_lexical_score(void)
{
    csilk_json_t* list = csilk_json_array();
    const char* titles[] = {"Revenue report", "Budget notes", "Operations", "Hiring"};
    const char* contents[] = {"Q3 revenue grew", "the plan", "the team", "the role"};
    for (size_t i = 0; i < 4; ++i) {
        csilk_json_t* obj = csilk_json_object();
        csilk_json_add_string(obj, "title", titles[i]);
        csilk_json_add_string(obj, "content", contents[i]);
        csilk_json_array_append(list, obj);
    }

    mem_query_token_t qtoks[2];
    size_t cnt = 0;
    ai_memory_tokenize("revenue the", qtoks, &cnt);
    assert(cnt == 1); /* "the" is a stopword */
    mem_query_token_t toks[2] = {{"revenue"}, {"the"}};
    double idf[2] = {0};

    ai_memory_compute_idf(list, toks, 2, idf);
    double expected_rev = log((4.0 - 1.0 + 0.5) / (1.0 + 0.5) + 1.0);
    double expected_the = 0.4; /* df=3: log((4-3+0.5)/(3+0.5)+1) clamped to floor 0.4 */
    assert(fabs(idf[0] - expected_rev) < 1e-9);
    assert(fabs(idf[1] - expected_the) < 1e-9);

    double defaults[2] = {9.0, 9.0};
    ai_memory_compute_idf(NULL, toks, 2, defaults);
    assert(defaults[0] == 1.0 && defaults[1] == 1.0);
    ai_memory_compute_idf(list, toks, 0, defaults);
    assert(defaults[0] == 1.0 && defaults[1] == 1.0);
    ai_memory_compute_idf(list, toks, 2, NULL);

    bool hit = false;
    double unit_idf[1] = {1.0};
    int score = ai_memory_score_lexical("Revenue Report", "rev", "Q3 revenue grew", toks, unit_idf, 1, &hit);
    assert(hit && score == 32);
    score = ai_memory_score_lexical("Other", "key", "unrelated", toks, unit_idf, 1, &hit);
    assert(!hit && score == 0);
    char long_content[420];
    memset(long_content, 'x', sizeof(long_content) - 1);
    long_content[sizeof(long_content) - 1] = '\0';
    memcpy(long_content, "revenue ", 8);
    int score_long =
        ai_memory_score_lexical("Revenue Report", "rev", long_content, toks, unit_idf, 1, &hit);
    assert(hit && score_long < 32);
    score = ai_memory_score_lexical("Revenue", NULL, NULL, toks, unit_idf, 0, &hit);
    assert(!hit && score == 0);
    score = ai_memory_score_lexical("Revenue", NULL, NULL, NULL, unit_idf, 1, &hit);
    assert(!hit && score == 0);
    csilk_json_free(list);
    printf("[PASS] IDF document frequency and lexical scoring/normalization\n");
}

int
main(void)
{
    test_tokenize_and_domain_tokens();
    test_should_skip_and_overlap();
    test_dates_and_decay();
    test_idf_and_lexical_score();
    printf("ALL ai-memory-ranker tests PASSED\n");
    return 0;
}
