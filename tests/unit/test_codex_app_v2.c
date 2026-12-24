#include "services/ai/coding/context/coding_bg_proc.h"

#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(void)
{
    char tmpl[] = "/tmp/pico-appv2-test-XXXXXX";
    char* ws = mkdtemp(tmpl);
    assert(ws != NULL);

    coding_bg_start_opts_t opts = {
        .shell = "/bin/sh",
        .login = false,
        .use_pty = true,
        .pty_cols = 80,
        .pty_rows = 24,
        .wait_ms = 300,
        .auto_reap_on_exit = false,
        .yield_until_idle = true,
    };
    char  proc_id[32] = {0};
    int   sid = -1;
    char* out = NULL;
    bool  running = false;
    int   ec = -1;
    bool  trunc = false;
    char  err[256] = {0};

    assert(coding_bg_proc_start_unified(ws,
                                        NULL,
                                        0,
                                        NULL,
                                        "/bin/sh",
                                        AI_SANDBOX_WORKSPACE_WRITE,
                                        false,
                                        &opts,
                                        proc_id,
                                        sizeof(proc_id),
                                        &sid,
                                        &out,
                                        &running,
                                        &ec,
                                        &trunc,
                                        err,
                                        sizeof(err)) == 0);
    assert(running);
    free(out);
    out = NULL;

    assert(coding_bg_proc_resize(proc_id, 132, 40, err, sizeof(err)) == 0);
    assert(coding_bg_proc_poll_unified(proc_id,
                                       "stty size\n",
                                       500,
                                       true,
                                       false,
                                       0,
                                       NULL,
                                       &sid,
                                       NULL,
                                       0,
                                       &out,
                                       &running,
                                       &ec,
                                       &trunc,
                                       err,
                                       sizeof(err)) == 0);
    assert(out != NULL && strstr(out, "40 132") != NULL);
    free(out);

    assert(coding_bg_proc_stop_signal(proc_id, SIGTERM, &ec, err, sizeof(err)) == 0);
    assert(coding_bg_proc_resize("bg_missing_999", 80, 24, err, sizeof(err)) != 0);

    rmdir(ws);
    printf("ALL test_codex_app_v2 assertions PASSED.\n");
    return 0;
}
