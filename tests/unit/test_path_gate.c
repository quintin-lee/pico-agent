/**
 * @file test_path_gate.c
 * @brief Unit tests for the P1-3 fine-grained path/command approval gates.
 *
 * Calls ai_path_gate_assess() directly against a temporary workspace; no
 * policy.c or dispatch wiring is required.
 */
#include "services/ai/policy/path_gate.h"

#include "csilk/csilk.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static csilk_json_t*
args_with(const char* key, const char* val)
{
    csilk_json_t* o = csilk_json_object();
    assert(o != NULL);
    csilk_json_add_string(o, key, val);
    return o;
}

int
main(void)
{
    char ws_tpl[] = "/tmp/pico-pg-XXXXXX";
    char* ws = mkdtemp(ws_tpl);
    assert(ws != NULL);
    char out_tpl[] = "/tmp/pico-pg-out-XXXXXX";
    char* out = mkdtemp(out_tpl);
    assert(out != NULL);

    ai_path_gate_clear_grants();

    /* 1. Sensitive read forces confirmation. */
    {
        csilk_json_t* a = args_with("path", ".env");
        ai_path_gate_result_t r = ai_path_gate_assess(ws, "read_file", a);
        printf("[1] sensitive read: type=%d force=%d reason=%s\n", r.type, r.force_confirmation, r.reason);
        assert(r.force_confirmation);
        assert(r.type == AI_PATH_GATE_SENSITIVE_READ);
        csilk_json_free(a);
    }

    /* 1b. Content-retrieval tools (search/list/find) gate sensitive paths too:
     *     they can exfiltrate a secret file to the model just like read_file. */
    {
        static const char* const k_tools[] = {"search_files", "list_dir", "find_files"};
        for (size_t ti = 0; ti < sizeof(k_tools) / sizeof(k_tools[0]); ti++) {
            csilk_json_t* a = args_with("path", "~/.ssh/id_rsa");
            ai_path_gate_result_t r = ai_path_gate_assess(ws, k_tools[ti], a);
            printf("[1b] %s sensitive: type=%d force=%d\n", k_tools[ti], r.type, r.force_confirmation);
            assert(r.force_confirmation);
            assert(r.type == AI_PATH_GATE_SENSITIVE_READ);
            csilk_json_free(a);
        }
        /* A normal path under the search tools is not gated. */
        csilk_json_t* b = args_with("path", "src");
        ai_path_gate_result_t r2 = ai_path_gate_assess(ws, "search_files", b);
        assert(!r2.force_confirmation);
        csilk_json_free(b);
    }

    /* 2. Non-sensitive write inside the workspace is auto-approved. */
    {
        csilk_json_t* a = args_with("path", "src/main.c");
        ai_path_gate_result_t r = ai_path_gate_assess(ws, "apply_patch", a);
        printf("[2] inside write: type=%d force=%d\n", r.type, r.force_confirmation);
        assert(!r.force_confirmation);
        assert(r.type == AI_PATH_GATE_NONE);
        csilk_json_free(a);
    }

    /* 3. Write outside the workspace forces confirmation. */
    {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/file.c", out);
        csilk_json_t* a = args_with("path", p);
        ai_path_gate_result_t r = ai_path_gate_assess(ws, "apply_patch", a);
        printf("[3] outside write: type=%d force=%d\n", r.type, r.force_confirmation);
        assert(r.force_confirmation);
        assert(r.type == AI_PATH_GATE_WRITE_OUTSIDE);
        csilk_json_free(a);
    }

    /* 4. A '..' escape forces confirmation. */
    {
        csilk_json_t* a = args_with("path", "../outside.c");
        ai_path_gate_result_t r = ai_path_gate_assess(ws, "apply_patch", a);
        printf("[4] escape write: type=%d force=%d\n", r.type, r.force_confirmation);
        assert(r.force_confirmation);
        assert(r.type == AI_PATH_GATE_WRITE_ESCAPE);
        csilk_json_free(a);
    }

    /* 5. An "Always" grant for the directory suppresses the outside-write gate. */
    {
        ai_path_gate_grant_dir(ws, out);
        assert(ai_path_gate_dir_granted(ws, out));
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/file.c", out);
        csilk_json_t* a = args_with("path", p);
        ai_path_gate_result_t r = ai_path_gate_assess(ws, "apply_patch", a);
        printf("[5] granted outside write: type=%d force=%d\n", r.type, r.force_confirmation);
        assert(!r.force_confirmation);
        assert(r.type == AI_PATH_GATE_NONE);
        csilk_json_free(a);
    }

    /* 6. Bash rm gates: outside forces, unresolvable fails closed, inside is fine. */
    {
        ai_path_gate_clear_grants();
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "rm %s/file", out);
        csilk_json_t* a = args_with("command", p);
        ai_path_gate_result_t r = ai_path_gate_assess(ws, "shell_exec", a);
        printf("[6a] rm outside: type=%d force=%d\n", r.type, r.force_confirmation);
        assert(r.force_confirmation);
        assert(r.type == AI_PATH_GATE_BASH_OUTSIDE);
        csilk_json_free(a);

        csilk_json_t* b = args_with("command", "rm $HOME/x");
        ai_path_gate_result_t r2 = ai_path_gate_assess(ws, "shell_exec", b);
        printf("[6b] rm unresolvable: type=%d force=%d\n", r2.type, r2.force_confirmation);
        assert(r2.force_confirmation);
        assert(r2.type == AI_PATH_GATE_BASH_UNRESOLVED);
        csilk_json_free(b);

        char q[PATH_MAX];
        snprintf(q, sizeof(q), "rm %s/inside_file", ws);
        csilk_json_t* c = args_with("command", q);
        ai_path_gate_result_t r3 = ai_path_gate_assess(ws, "shell_exec", c);
        printf("[6c] rm inside: type=%d force=%d\n", r3.type, r3.force_confirmation);
        assert(!r3.force_confirmation);
        csilk_json_free(c);

        /* 6d. rm of a sensitive path inside the workspace still forces a prompt
         *     (JeikCode decision matrix: sensitive target -> prompt EVERY time). */
        char s[PATH_MAX];
        snprintf(s, sizeof(s), "rm %s/.env", ws);
        csilk_json_t* d = args_with("command", s);
        ai_path_gate_result_t r4 = ai_path_gate_assess(ws, "shell_exec", d);
        printf("[6d] rm sensitive inside: type=%d force=%d\n", r4.type, r4.force_confirmation);
        assert(r4.force_confirmation);
        assert(r4.type == AI_PATH_GATE_BASH_SENSITIVE);
        csilk_json_free(d);
    }

    ai_path_gate_clear_grants();
    printf("OK\n");
    rmdir(ws);
    rmdir(out);
    return 0;
}
