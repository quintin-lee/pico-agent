#include "services/ai/runtime/loop_segment_internal.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int
main(void)
{
    char out[512];

    /* 1. Below the one-shot window AND below the pressure zone: no notice.
     *    cap=12 => warn_rem=3 (cap/6), one-shot at next_local==9;
     *    pressure zone from cap*7/10==8 (integer division). Turns 1..7 silent. */
    loop_segment_state_t seg = {0};
    for (int i = 1; i <= 7; i++) {
        loop_budget_notice_kind_t k = loop_budget_plan_notice(12, i, &seg, out, sizeof(out));
        assert(k == LOOP_BUDGET_NOTICE_NONE);
    }
    printf("[PASS] silent below one-shot window\n");

    /* 2. Pressure zone starts at cap*7/10 (integer division): turn 8 soft. */
    loop_segment_state_t segp = {0};
    loop_budget_notice_kind_t k = loop_budget_plan_notice(12, 8, &segp, out, sizeof(out));
    assert(k == LOOP_BUDGET_NOTICE_SOFT);
    assert(strstr(out, "Budget pressure: 8/12") != NULL);
    printf("[PASS] pressure zone entry (integer 70%%)\n");

    /* 3. One-shot fires exactly once at rem==warn_rem (turn 9, fresh state). */
    loop_segment_state_t seg2 = {0};
    loop_budget_notice_kind_t k2 = loop_budget_plan_notice(12, 9, &seg2, out, sizeof(out));
    assert(k2 == LOOP_BUDGET_NOTICE_ONE_SHOT);
    assert(strstr(out, "3 turns left (9/12)") != NULL);
    k2 = loop_budget_plan_notice(12, 10, &seg2, out, sizeof(out));
    assert(k2 != LOOP_BUDGET_NOTICE_ONE_SHOT); /* never fires twice */
    printf("[PASS] one-shot fires once\n");

    /* 3b. Soft reminder with one-shot already consumed. */
    loop_segment_state_t seg2b = {0};
    seg2b.budget_warned = true; /* one-shot consumed */
    k2 = loop_budget_plan_notice(12, 10, &seg2b, out, sizeof(out));
    assert(k2 == LOOP_BUDGET_NOTICE_SOFT);
    assert(strstr(out, "Budget pressure: 10/12") != NULL);
    assert(seg2b.budget_soft_fired == 1);
    printf("[PASS] soft pressure reminder\n");

    /* 4. Soft budget is bounded at 3. */
    loop_segment_state_t seg3 = {0};
    seg3.budget_warned = true;
    for (int i = 0; i < 3; i++) {
        k = loop_budget_plan_notice(20, 15 + i, &seg3, out, sizeof(out));
        assert(k == LOOP_BUDGET_NOTICE_SOFT);
    }
    k = loop_budget_plan_notice(20, 18, &seg3, out, sizeof(out));
    assert(k == LOOP_BUDGET_NOTICE_NONE); /* soft budget exhausted */
    printf("[PASS] soft budget bounded at 3\n");

    /* 5. FINAL notice on the last executing turn (cap-1), overrides soft. */
    loop_segment_state_t seg4 = {0};
    seg4.budget_warned = true;
    seg4.budget_soft_fired = 3; /* soft exhausted; FINAL must still fire */
    k = loop_budget_plan_notice(12, 11, &seg4, out, sizeof(out));
    assert(k == LOOP_BUDGET_NOTICE_FINAL);
    assert(strstr(out, "FINAL turn (11/12)") != NULL);
    assert(strstr(out, "Do not start new exploration") != NULL);
    assert(seg4.budget_final_fired);
    printf("[PASS] final-turn hard notice\n");

    /* 6. Outside pressure zone and past one-shot: no notice. */
    loop_segment_state_t seg5 = {0};
    k = loop_budget_plan_notice(12, 5, &seg5, out, sizeof(out));
    assert(k == LOOP_BUDGET_NOTICE_NONE);
    printf("[PASS] mid-run silent\n");

    /* 7. Degenerate inputs are safe. */
    k = loop_budget_plan_notice(3, 1, &seg, out, sizeof(out)); /* cap < 6 */
    assert(k == LOOP_BUDGET_NOTICE_NONE);
    k = loop_budget_plan_notice(12, 12, &seg, out, sizeof(out)); /* == cap: loop ended */
    assert(k == LOOP_BUDGET_NOTICE_NONE);
    k = loop_budget_plan_notice(12, 0, &seg, out, sizeof(out));
    assert(k == LOOP_BUDGET_NOTICE_NONE);
    k = loop_budget_plan_notice(12, 1, NULL, out, sizeof(out));
    assert(k == LOOP_BUDGET_NOTICE_NONE);
    printf("[PASS] degenerate inputs safe\n");

    printf("ALL budget-notice tests PASSED\n");
    return 0;
}