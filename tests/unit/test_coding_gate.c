/**
 * @file test_coding_gate.c
 * @brief Unit tests for the unified remote/local coding-tools security gate
 *        (ai_runtime_coding_tools_gate_blocked) shared by the tool dispatcher
 *        and the runtime loop dispatchers.
 */
#include "services/ai/runtime/context.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int
main(void)
{
    /* 1. Coding tools disabled: always blocked (remote HTTP chat path). */
    assert(ai_runtime_coding_tools_gate_blocked(false, "", ""));
    assert(ai_runtime_coding_tools_gate_blocked(false, "/ws", ""));
    assert(ai_runtime_coding_tools_gate_blocked(false, "", "runner-1"));

    /* 2. Enabled without workspace or runner: blocked (no execution target). */
    assert(ai_runtime_coding_tools_gate_blocked(true, "", ""));
    assert(ai_runtime_coding_tools_gate_blocked(true, NULL, NULL));

    /* 3. Enabled with a workspace root: allowed (explicit local mode). */
    assert(!ai_runtime_coding_tools_gate_blocked(true, "/tmp/ws", ""));

    /* 4. Enabled with a paired runner: allowed (remote Runner dispatch). */
    assert(!ai_runtime_coding_tools_gate_blocked(true, "", "runner-1"));
    assert(!ai_runtime_coding_tools_gate_blocked(true, "/tmp/ws", "runner-1"));

    /* 5. Error JSON is a stable, parseable rejection contract for the LLM. */
    char* err = ai_runtime_coding_tools_gate_error_json();
    assert(err != NULL);
    assert(strstr(err, "\"coding_tools_disabled\"") != NULL);
    assert(strstr(err, "workspace root or paired runner") != NULL);

    /* 6. Error JSON is identical across call sites (single source of truth). */
    char* err2 = ai_runtime_coding_tools_gate_error_json();
    assert(err2 != NULL);
    char* err3 = ai_runtime_coding_tools_gate_error_json();
    assert(err3 != NULL && strcmp(err, err2) == 0 && strcmp(err, err3) == 0);
    free(err);
    free(err2);
    free(err3);

    printf("coding gate tests passed\n");
    return 0;
}