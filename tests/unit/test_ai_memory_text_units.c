/**
 * @file test_ai_memory_text_units.c
 * @brief Direct unit tests for user memory text sanitization, key normalization and multi-turn query building.
 */
#include "services/ai/memory/user_memory.h"
#include "services/ai/memory/user_memory_internal.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
test_validate_kind(void)
{
    assert(ai_user_memory_validate_kind("profile"));
    assert(ai_user_memory_validate_kind("preference"));
    assert(ai_user_memory_validate_kind("rule"));
    assert(ai_user_memory_validate_kind("fact"));
    assert(!ai_user_memory_validate_kind("Profile"));
    assert(!ai_user_memory_validate_kind("other"));
    assert(!ai_user_memory_validate_kind(""));
    assert(!ai_user_memory_validate_kind(NULL));
    printf("[PASS] memory kind validation\n");
}

static void
test_normalize_key(void)
{
    char out[80];
    ai_user_memory_normalize_key("My Key: Foo.Bar", NULL, out, sizeof(out));
    assert(strcmp(out, "my_key_foo_bar") == 0);

    ai_user_memory_normalize_key(NULL, "Fact Title", out, sizeof(out));
    assert(strcmp(out, "fact_title") == 0);

    ai_user_memory_normalize_key("", NULL, out, sizeof(out));
    assert(strcmp(out, "mem_default") == 0);

    ai_user_memory_normalize_key(NULL, NULL, out, sizeof(out));
    assert(strcmp(out, "mem_default") == 0);

    ai_user_memory_normalize_key("  --A--  ", NULL, out, sizeof(out));
    assert(strncmp(out, "mem_", 4) == 0);
    assert(strlen(out) == 20);

    char longraw[128];
    memset(longraw, 'A', 100);
    longraw[100] = '\0';
    ai_user_memory_normalize_key(longraw, NULL, out, sizeof(out));
    assert(strlen(out) == 64);

    ai_user_memory_normalize_key("x", NULL, NULL, sizeof(out));
    ai_user_memory_normalize_key("x", NULL, out, 0);
    printf("[PASS] memory key normalization, slug/hash fallback and length cap\n");
}

static void
test_utf8_prefix_and_sanitize(void)
{
    assert(ai_user_memory_utf8_prefix_len("abc", 3) == 3);
    assert(ai_user_memory_utf8_prefix_len("abc\xC3", 4) == 3);
    assert(ai_user_memory_utf8_prefix_len("\xC3\xA9", 2) == 2);
    assert(ai_user_memory_utf8_prefix_len("a\xE4\xB8", 3) == 1);
    assert(ai_user_memory_utf8_prefix_len("\x80\x80", 2) == 0);
    assert(ai_user_memory_utf8_prefix_len("\xE4\xBD\xA0", 3) == 3);
    assert(ai_user_memory_utf8_prefix_len(NULL, 5) == 0);
    assert(ai_user_memory_utf8_prefix_len("abc", 0) == 0);

    char out[256];
    ai_user_memory_sanitize_text("  hello   world\n\t `code` [x]  ", out, sizeof(out));
    assert(strcmp(out, "hello world 'code' (x)") == 0);
    ai_user_memory_sanitize_text("a\x1F" "b", out, sizeof(out));
    assert(strcmp(out, "a b") == 0);
    ai_user_memory_sanitize_text("\x01\x02", out, sizeof(out));
    assert(out[0] == '\0');
    ai_user_memory_sanitize_text(NULL, out, sizeof(out));
    assert(out[0] == '\0');
    ai_user_memory_sanitize_text("[x]", NULL, sizeof(out));
    ai_user_memory_sanitize_text("[x]", out, 0);

    char small[4];
    ai_user_memory_sanitize_text("\xE4\xBD\xA0\xE5\xA5\xBD", small, sizeof(small));
    assert(strcmp(small, "\xE4\xBD\xA0") == 0);
    printf("[PASS] UTF-8 prefix boundaries and text sanitization/truncation\n");
}

static void
test_multiturn_query(void)
{
    char out[512];
    csilk_json_t* hist = csilk_json_parse(
        "[{\"role\":\"user\",\"content\":\"old topic\"},"
        "{\"role\":\"assistant\",\"content\":\"answer\"},"
        "{\"role\":\"user\",\"content\":\"earlier about `budget` [now]\"}]");
    assert(hist != NULL);
    ai_user_memory_build_multiturn_query(hist, "what about this?", out, sizeof(out));
    assert(strcmp(out, "what about this? earlier about 'budget' (now)") == 0);

    csilk_json_t* same = csilk_json_parse(
        "[{\"role\":\"user\",\"content\":\"older context\"},"
        "{\"role\":\"user\",\"content\":\"repeat me\"}]");
    ai_user_memory_build_multiturn_query(same, "repeat me", out, sizeof(out));
    assert(strcmp(out, "repeat me older context") == 0);
    csilk_json_free(same);

    char longq[160];
    memset(longq, 'a', 120);
    longq[120] = '\0';
    ai_user_memory_build_multiturn_query(hist, longq, out, sizeof(out));
    assert(strcmp(out, longq) == 0);

    memset(longq, 'b', 105);
    strcpy(longq + 105, " continue");
    ai_user_memory_build_multiturn_query(hist, longq, out, sizeof(out));
    assert(strncmp(out, longq, strlen(longq)) == 0);
    assert(strstr(out, "earlier about 'budget' (now)") != NULL);

    ai_user_memory_build_multiturn_query(hist, "", out, sizeof(out));
    assert(out[0] == '\0');
    ai_user_memory_build_multiturn_query(NULL, "standalone query", out, sizeof(out));
    assert(strcmp(out, "standalone query") == 0);
    ai_user_memory_build_multiturn_query(hist, NULL, out, sizeof(out));
    assert(out[0] == '\0');
    ai_user_memory_build_multiturn_query(hist, "x", NULL, sizeof(out));
    ai_user_memory_build_multiturn_query(hist, "x", out, 0);
    csilk_json_free(hist);
    printf("[PASS] multi-turn query selection, sanitization and long-query gating\n");
}

int
main(void)
{
    test_validate_kind();
    test_normalize_key();
    test_utf8_prefix_and_sanitize();
    test_multiturn_query();
    printf("ALL ai-memory-text tests PASSED\n");
    return 0;
}
