#include "services/ai/runtime/loop_image_budget.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Build a base64 data URL with the given payload length (heap string). */
static char*
mk_data_url(size_t b64_len)
{
    static const char k_prefix[] = "data:image/png;base64,";
    size_t            plen = strlen(k_prefix);
    size_t            total = plen + b64_len + 1;
    char*             s = (char*)malloc(total);
    memcpy(s, k_prefix, plen);
    for (size_t i = 0; i < b64_len; i++) {
        s[plen + i] = (char)('A' + (i % 26));
    }
    s[total - 1] = '\0';
    return s;
}

/* Free a stack-allocated message array (contents are heap strings). */
static void
free_stack_msgs(csilk_ai_message_t* msgs, size_t mc)
{
    for (size_t i = 0; i < mc; i++) {
        free((void*)msgs[i].content);
    }
}

int
main(void)
{
    /* 1. Budget disabled (0/0): zero rewrite even with images present. */
    {
        csilk_ai_message_t msgs[2];
        msgs[0].role = "user";
        msgs[0].content = strdup("look at data:image/png;base64,AAAA");
        msgs[1].role = "user";
        msgs[1].content = strdup("and data:image/png;base64,BBBB");
        loop_image_budget_stats_t st = {0};
        size_t n = loop_project_outbound_images(msgs, 2, 0, 0, &st);
        assert(n == 0);
        assert(st.initial_count == 0); /* budget disabled => early return, no inventory */
        assert(strstr(msgs[0].content, "data:image/png;base64,AAAA") != NULL);
        free_stack_msgs(msgs, 2);
        printf("[PASS] budget disabled: zero rewrite\n");
    }

    /* 2. Under red lines: zero rewrite. 3 images, max 4 => untouched. */
    {
        char* u1 = mk_data_url(1024);
        char* u2 = mk_data_url(1024);
        char* u3 = mk_data_url(1024);
        char  c1[1200];
        char  c2[1200];
        char  c3[1200];
        snprintf(c1, sizeof(c1), "img1 %s end", u1);
        snprintf(c2, sizeof(c2), "img2 %s end", u2);
        snprintf(c3, sizeof(c3), "img3 %s end", u3);
        free(u1);
        free(u2);
        free(u3);
        csilk_ai_message_t msgs[3];
        msgs[0].role = "user";
        msgs[0].content = strdup(c1);
        msgs[1].role = "user";
        msgs[1].content = strdup(c2);
        msgs[2].role = "user";
        msgs[2].content = strdup(c3);
        loop_image_budget_stats_t st = {0};
        size_t n = loop_project_outbound_images(msgs, 3, 4, 0, &st);
        assert(n == 0);
        assert(st.initial_count == 3);
        assert(strstr(msgs[2].content, "data:image/png") != NULL);
        free_stack_msgs(msgs, 3);
        printf("[PASS] under red lines: zero rewrite\n");
    }

    /* 3. Count breach: 6 images, max 4 => lo_count = 2, trim oldest until
     *    count <= 2 (4 trimmed); newest kept. */
    {
        csilk_ai_message_t msgs[6];
        char bufs[6][1100];
        for (int i = 0; i < 6; i++) {
            char* u = mk_data_url(1024);
            snprintf(bufs[i], sizeof(bufs[i]), "img%d %s end", i + 1, u);
            free(u);
            msgs[i].role = "user";
            msgs[i].content = strdup(bufs[i]);
        }
        loop_image_budget_stats_t st = {0};
        size_t n = loop_project_outbound_images(msgs, 6, 4, 0, &st);
        assert(n == 4);
        assert(st.initial_count == 6);
        assert(st.trimmed_count == 4);
        /* oldest 4 replaced by placeholders; newest 2 (lo_count = 4/2) kept */
        assert(strstr(msgs[0].content, "Historical image omitted") != NULL);
        assert(strstr(msgs[0].content, "data:image/png") == NULL);
        assert(strstr(msgs[3].content, "Historical image omitted") != NULL);
        assert(strstr(msgs[4].content, "data:image/png") != NULL);
        assert(strstr(msgs[5].content, "data:image/png") != NULL); /* newest kept */
        free_stack_msgs(msgs, 6);
        printf("[PASS] count breach: hysteresis trim to 50%%\n");
    }

    /* 4. Byte breach: 3 x ~1MB images, max 1MB => trim with newest protected. */
    {
        char* u = mk_data_url(1024 * 1024);
        char* c = (char*)malloc(strlen(u) + 64);
        csilk_ai_message_t msgs[3];
        for (int i = 0; i < 3; i++) {
            snprintf(c, strlen(u) + 64, "img%d %s end", i + 1, u);
            msgs[i].role = "user";
            msgs[i].content = strdup(c);
        }
        free(u);
        free(c);
        loop_image_budget_stats_t st = {0};
        size_t n = loop_project_outbound_images(msgs, 3, 0, 1, &st);
        assert(n >= 1);
        assert(st.trimmed_bytes > 0);
        assert(strstr(msgs[2].content, "data:image/png") != NULL); /* newest kept */
        free_stack_msgs(msgs, 3);
        printf("[PASS] byte breach: trim with newest protected\n");
    }

    /* 5. Non-image content untouched. */
    {
        csilk_ai_message_t msgs[2];
        msgs[0].role = "user";
        msgs[0].content = strdup("hello world");
        msgs[1].role = "assistant";
        msgs[1].content = strdup("no images here");
        loop_image_budget_stats_t st = {0};
        size_t n = loop_project_outbound_images(msgs, 2, 1, 1, &st);
        assert(n == 0);
        assert(st.initial_count == 0);
        assert(strcmp(msgs[0].content, "hello world") == 0);
        free_stack_msgs(msgs, 2);
        printf("[PASS] non-image content untouched\n");
    }

    /* 6. Degenerate inputs safe. */
    {
        assert(loop_project_outbound_images(NULL, 0, 4, 4, NULL) == 0);
        csilk_ai_message_t msgs[1];
        msgs[0].role = "user";
        msgs[0].content = strdup("data:image/png;base64,AAAA");
        assert(loop_project_outbound_images(msgs, 1, 4, 4, NULL) == 0);
        free_stack_msgs(msgs, 1);
        printf("[PASS] degenerate inputs safe\n");
    }

    printf("ALL image-budget tests PASSED\n");
    return 0;
}