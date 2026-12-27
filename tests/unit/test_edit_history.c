#include "services/ai/coding/context/coding_edit_history.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
write_file(const char* path, const char* content)
{
    FILE* f = fopen(path, "w");
    assert(f);
    fputs(content, f);
    fclose(f);
}

int
main(void)
{
    char path[] = "/tmp/pico-eh-XXXXXX";
    int  fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);

    coding_edit_history_clear();

    /* ---- Case 1: non-overlapping edits merge via rebase ---- */
    const char* v1 = "A\nB\nC\nD\nE\n";
    const char* v2 = "A2\nB\nC\nD\nE\n"; /* external edit: A -> A2 */
    const char* patch =
        "--- a/f\n+++ b/f\n@@ -1,5 +1,5 @@\n A\n B\n C\n D\n-E\n+E2\n";
    const char* expected = "A2\nB\nC\nD\nE2\n";

    write_file(path, v1);
    coding_edit_history_record(path, v1, strlen(v1));
    write_file(path, v2); /* simulate external modification */

    bool rebased = false;
    char* out = NULL;
    size_t out_len = 0;
    char err[256] = {0};
    bool ok = coding_edit_history_apply_patch(
        path, v2, strlen(v2), patch, &out, &out_len, &rebased, err, sizeof(err));
    printf("case1 ok=%d rebased=%d out='%s' err='%s'\n", ok, rebased, out ? out : "(null)", err);
    assert(ok);
    assert(rebased);
    assert(out && strcmp(out, expected) == 0);
    free(out);

    /* ---- Case 2: overlapping edits fail without corruption ---- */
    const char* v2b = "A\nB\nC\nD\nE-EXTERNAL\n"; /* external edit touches E too */
    coding_edit_history_clear();
    write_file(path, v1);
    coding_edit_history_record(path, v1, strlen(v1));
    write_file(path, v2b);

    rebased = false;
    out = NULL;
    out_len = 0;
    err[0] = 0;
    ok = coding_edit_history_apply_patch(
        path, v2b, strlen(v2b), patch, &out, &out_len, &rebased, err, sizeof(err));
    printf("case2 ok=%d rebased=%d out='%s' err='%s'\n", ok, rebased, out ? out : "(null)", err);
    /* Direct apply fails (E context changed) and rebase conflicts -> overall failure. */
    assert(!ok);
    free(out);

    /* ---- Case 3: direct apply still works when no drift ---- */
    coding_edit_history_clear();
    const char* cur = "A\nB\nC\nD\nE\n";
    rebased = false;
    out = NULL;
    out_len = 0;
    ok = coding_edit_history_apply_patch(
        path, cur, strlen(cur), patch, &out, &out_len, &rebased, err, sizeof(err));
    printf("case3 ok=%d rebased=%d out='%s'\n", ok, rebased, out ? out : "(null)");
    assert(ok);
    assert(!rebased);
    assert(out && strcmp(out, "A\nB\nC\nD\nE2\n") == 0);
    free(out);

    coding_edit_history_clear();
    unlink(path);
    printf("OK\n");
    return 0;
}
