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

#define PG_CMD_CAP (PATH_MAX * 2 + 256)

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


    /* 7. Destructive bash workspace gate covers rm/rmdir/unlink/mv/cp/shred/
     *    truncate/dd and shell redirect writes, not only `rm`. */
    {
        ai_path_gate_clear_grants();
        char o[PATH_MAX];
        snprintf(o, sizeof(o), "%s/out", out);
        static const char* const outside_cases[] = {
            NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
        };
        (void)outside_cases;
        char c1[PG_CMD_CAP], c2[PG_CMD_CAP], c3[PG_CMD_CAP], c4[PG_CMD_CAP], c5[PG_CMD_CAP];
        char c6[PG_CMD_CAP], c7[PG_CMD_CAP], c8[PG_CMD_CAP], c9[PG_CMD_CAP], c10[PG_CMD_CAP], c11[PG_CMD_CAP];
        snprintf(c1, sizeof(c1), "rmdir %s/dir", o);
        snprintf(c2, sizeof(c2), "unlink %s/file", o);
        snprintf(c3, sizeof(c3), "mv %s/src %s/dest", ws, o);
        snprintf(c4, sizeof(c4), "mv %s/inside %s/moved", ws, o);
        snprintf(c5, sizeof(c5), "cp %s/inside %s/copied", ws, o);
        snprintf(c6, sizeof(c6), "cp -t %s src", o);
        snprintf(c7, sizeof(c7), "shred -u %s/file", o);
        snprintf(c8, sizeof(c8), "truncate -s 0 %s/file", o);
        snprintf(c9, sizeof(c9), "dd if=/dev/zero of=%s/file bs=1 count=1", o);
        snprintf(c10, sizeof(c10), "echo hi > %s/out.txt", o);
        snprintf(c11, sizeof(c11), "echo hi >> /tmp/pico-pg-redirect-out-XXXXXX");
        const char* cases[] = {c1, c2, c3, c4, c5, c6, c7, c8, c9, c10};
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            csilk_json_t* a = args_with("command", cases[i]);
            ai_path_gate_result_t r = ai_path_gate_assess(ws, "shell_exec", a);
            printf("[7.%zu] destructive outside '%s': type=%d force=%d reason=%s\n",
                   i, cases[i], r.type, r.force_confirmation, r.reason);
            assert(r.force_confirmation);
            csilk_json_free(a);
        }

        /* Wrapped commands, quotes and backslash escapes still gate. */
        char w1[PG_CMD_CAP], w2[PG_CMD_CAP], w3[PG_CMD_CAP];
        snprintf(w1, sizeof(w1), "sudo rm -f %s/file", o);
        snprintf(w2, sizeof(w2), "\\rm %s/file", o);
        snprintf(w3, sizeof(w3), "rm \"%s/file\"", o);
        const char* wrapped[] = {w1, w2, w3};
        for (size_t i = 0; i < sizeof(wrapped) / sizeof(wrapped[0]); i++) {
            csilk_json_t* a = args_with("command", wrapped[i]);
            ai_path_gate_result_t r = ai_path_gate_assess(ws, "shell_exec", a);
            assert(r.force_confirmation);
            csilk_json_free(a);
        }

        /* Target-directory destination for mv is gated too. */
        char td[PG_CMD_CAP];
        snprintf(td, sizeof(td), "mv -t %s -- %s/inside", o, ws);
        csilk_json_t* atd = args_with("command", td);
        ai_path_gate_result_t rtd = ai_path_gate_assess(ws, "shell_exec", atd);
        assert(rtd.force_confirmation);
        csilk_json_free(atd);

        /* mv out of workspace is an equivalent delete even when destination is /tmp. */
        char mvt[PG_CMD_CAP];
        snprintf(mvt, sizeof(mvt), "mv %s/inside /tmp/pico-pg-moved-XXXXXX", ws);
        csilk_json_t* amv = args_with("command", mvt);
        ai_path_gate_result_t rmv = ai_path_gate_assess(ws, "shell_exec", amv);
        assert(rmv.force_confirmation);
        csilk_json_free(amv);

        /* Dynamic expansion or unresolved target fails closed. */
        csilk_json_t* au = args_with("command", "rmdir $HOME/.cache/foo");
        ai_path_gate_result_t ru = ai_path_gate_assess(ws, "shell_exec", au);
        assert(ru.force_confirmation && ru.type == AI_PATH_GATE_BASH_UNRESOLVED);
        csilk_json_free(au);
        csilk_json_t* ad = args_with("command", "dd of=$(echo /tmp/x)");
        ai_path_gate_result_t rd = ai_path_gate_assess(ws, "shell_exec", ad);
        assert(rd.force_confirmation && rd.type == AI_PATH_GATE_BASH_UNRESOLVED);
        csilk_json_free(ad);
        csilk_json_t* ar = args_with("command", "cd sub && truncate -s 0 app.log");
        ai_path_gate_result_t rr = ai_path_gate_assess(ws, "shell_exec", ar);
        printf("[7.cd] relative after cd: type=%d force=%d\n", rr.type, rr.force_confirmation);
        assert(rr.force_confirmation && rr.type == AI_PATH_GATE_BASH_UNRESOLVED);
        csilk_json_free(ar);

        /* Inside-workspace destructive ops are not forced by this gate. */
        char in1[PG_CMD_CAP], in2[PG_CMD_CAP], in3[PG_CMD_CAP];
        snprintf(in1, sizeof(in1), "truncate -s 0 %s/tmp.log", ws);
        snprintf(in2, sizeof(in2), "cp %s/a.txt %s/b.txt", ws, ws);
        snprintf(in3, sizeof(in3), "mv %s/a.txt %s/b.txt", ws, ws);
        const char* inside[] = {in1, in2, in3};
        for (size_t i = 0; i < sizeof(inside) / sizeof(inside[0]); i++) {
            csilk_json_t* a = args_with("command", inside[i]);
            ai_path_gate_result_t r = ai_path_gate_assess(ws, "shell_exec", a);
            assert(!r.force_confirmation);
            csilk_json_free(a);
        }
        /* Absolute target after cd remains classifiable. */
        char acd_out[PG_CMD_CAP];
        snprintf(acd_out, sizeof(acd_out), "cd sub && rm %s/file", o);
        csilk_json_t* aao = args_with("command", acd_out);
        ai_path_gate_result_t rao = ai_path_gate_assess(ws, "shell_exec", aao);
        assert(rao.force_confirmation);
        csilk_json_free(aao);
        /* Sensitive target for other destructive commands (any location). */
        char sens[PG_CMD_CAP];
        snprintf(sens, sizeof(sens), "unlink %s/.env", ws);
        csilk_json_t* asens = args_with("command", sens);
        ai_path_gate_result_t rsens = ai_path_gate_assess(ws, "shell_exec", asens);
        assert(rsens.force_confirmation && rsens.type == AI_PATH_GATE_BASH_SENSITIVE);
        csilk_json_free(asens);
        /* Redirect to sensitive path gates even inside workspace. */
        char redir_sens[PG_CMD_CAP];
        snprintf(redir_sens, sizeof(redir_sens), "echo token > %s/.env.local", ws);
        csilk_json_t* ars = args_with("command", redir_sens);
        ai_path_gate_result_t rrs = ai_path_gate_assess(ws, "shell_exec", ars);
        assert(rrs.force_confirmation && rrs.type == AI_PATH_GATE_BASH_SENSITIVE);
        csilk_json_free(ars);
        /* Quoted > or comparisons are not redirect writes. */
        csilk_json_t* acmp = args_with("command", "test 3 > 2 && echo \"a > /tmp/x\"");
        ai_path_gate_result_t rcmp = ai_path_gate_assess(ws, "shell_exec", acmp);
        printf("[7.cmp] comparison: force=%d type=%d\n", rcmp.force_confirmation, rcmp.type);
        assert(!rcmp.force_confirmation);
        csilk_json_free(acmp);
        ai_path_gate_clear_grants();
    }

    ai_path_gate_clear_grants();
    printf("OK\n");
    rmdir(ws);
    rmdir(out);
    return 0;
}
