/**
 * @file test_sandbox_runtime_units.c
 * @brief Dynamic runtime verification of the coding sandbox backends.
 *
 * Complements the existing coverage:
 *   - test_coding_core.c / test_lsp.c inspect the bwrap argv statically
 *     (masks present, --unshare-net emitted) but never EXECUTE a sandboxed
 *     command and assert the isolation actually holds.
 *   - test_codex_parity.c exercises Landlock filesystem semantics but forces
 *     PICO_AGENT_SANDBOX_BACKEND=landlock and skips network/tmpfs/mask checks.
 *
 * This suite runs real commands under the DEFAULT backend selection and asserts
 * the invariants end-to-end:
 *   1. Network isolation: with allow_network=false the child sees a fresh netns
 *      (exactly one interface, lo) via /proc/net/dev; with allow_network=true it
 *      sees the host's interfaces.
 *   2. /tmp privacy: the child's /tmp is a private tmpfs — files created there
 *      are invisible to the host.
 *   3. Credential masking: $HOME/.ssh (and friends) are tmpfs-masked, so a
 *      sandboxed `cat` cannot read real key material.
 *   4. Filesystem semantics on the default backend: READ_ONLY blocks writes,
 *      WORKSPACE_WRITE allows inside-but-not-outside, DANGER_FULL_ACCESS allows
 *      everything.
 *
 * The suite normally skips backend-specific checks (not fails) when a backend
 * is unavailable, so it stays green on hosts without bwrap/Landlock. Set
 * PICO_SANDBOX_REQUIRE_BACKEND=1 (as CI does) to turn those skips into hard
 * failures instead: a runtime-isolation suite that silently verified nothing
 * is worse than no suite, because it reports green while proving nothing.
 */
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_types.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
write_text(const char* path, const char* content)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    fwrite(content, 1, strlen(content), fp);
    fclose(fp);
}

/* Run a command under the default backend selection. Returns the coding_shell_run
 * return (0 = the run itself completed; the child's exit code is in out->exit_code). */
static bool
run_sandbox(const char* ws, const char* cmd, bool allow_network, ai_sandbox_mode_t mode,
            coding_shell_result_t* out)
{
    return coding_shell_run(ws, NULL, cmd, mode, allow_network, 8000, NULL, NULL, NULL, out) == 0;
}

/* Count interface lines in a /proc/net/dev dump. The two header lines contain no
 * ':', so "line contains a colon" identifies exactly the interface rows. */
static int
count_net_dev_interfaces(const char* dev_text)
{
    if (!dev_text) {
        return 0;
    }
    int count = 0;
    const char* p = dev_text;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t linelen = nl ? (size_t)(nl - p) : strlen(p);
        bool has_colon = false;
        for (size_t i = 0; i < linelen; i++) {
            if (p[i] == ':') {
                has_colon = true;
                break;
            }
        }
        if (has_colon) {
            count++;
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    return count;
}

int
main(void)
{
    /* Deterministic backend selection: never inherit a forced backend/strict mode. */
    unsetenv("PICO_AGENT_SANDBOX_BACKEND");
    unsetenv("PICO_AGENT_SANDBOX_STRICT");

    bool bwrap = coding_bwrap_available();
    bool landlock = coding_landlock_available();
    printf("[INFO] bwrap=%d landlock=%d (abi=%d)\n", bwrap ? 1 : 0, landlock ? 1 : 0,
           coding_landlock_abi_version());

    /* Fail-closed opt-in: when PICO_SANDBOX_REQUIRE_BACKEND=1 (set by CI), a
     * host with no usable backend must FAIL rather than silently skip every
     * check and report green. */
    const char* require_backend = getenv("PICO_SANDBOX_REQUIRE_BACKEND");
    bool        require = require_backend && strcmp(require_backend, "1") == 0;
    if (require && !bwrap && !landlock) {
        fprintf(stderr,
                "[FAIL] PICO_SANDBOX_REQUIRE_BACKEND=1 but no sandbox backend is "
                "available (bwrap=0 landlock=0); refusing to report a green run that "
                "verified nothing\n");
        return 1;
    }

    char ws_tmpl[] = "/tmp/pico-sbx-rt-ws-XXXXXX";
    char out_tmpl[] = "/tmp/pico-sbx-rt-out-XXXXXX";
    char* ws = mkdtemp(ws_tmpl);
    char* outdir = mkdtemp(out_tmpl);
    assert(ws != NULL && outdir != NULL);

    char inside[600];
    snprintf(inside, sizeof(inside), "%s/inside.txt", ws);
    write_text(inside, "sandbox-runtime-probe\n");

    coding_shell_result_t r;

    if (bwrap) {
        /* ---- 1. Network isolation via --unshare-net ---- */
        assert(run_sandbox(ws, "cat /proc/net/dev", false, AI_SANDBOX_WORKSPACE_WRITE, &r));
        assert(strstr(r.sandbox_backend, "bwrap") != NULL);
        int denied_ifaces = count_net_dev_interfaces(r.stdout_buf);
        assert(denied_ifaces == 1); /* fresh netns: only lo */
        assert(r.stdout_buf && strstr(r.stdout_buf, "lo:") != NULL);
        coding_shell_result_free(&r);

        assert(run_sandbox(ws, "cat /proc/net/dev", true, AI_SANDBOX_WORKSPACE_WRITE, &r));
        int allowed_ifaces = count_net_dev_interfaces(r.stdout_buf);
        assert(allowed_ifaces >= denied_ifaces); /* host netns has at least lo */
        coding_shell_result_free(&r);
        printf("[PASS] bwrap network isolation (denied netns exposes exactly one loopback iface)\n");

        /* ---- 2. /tmp is a private tmpfs ---- */
        assert(run_sandbox(ws, "touch /tmp/pico-sbx-rt-tmpfs-probe", false,
                           AI_SANDBOX_WORKSPACE_WRITE, &r));
        coding_shell_result_free(&r);
        assert(access("/tmp/pico-sbx-rt-tmpfs-probe", F_OK) != 0); /* invisible to host */
        printf("[PASS] bwrap /tmp is a private tmpfs (child writes invisible to host)\n");

        /* ---- 3. Credential-directory masking ---- */
        char home_tmpl[] = "/tmp/pico-sbx-rt-home-XXXXXX";
        char* fake_home = mkdtemp(home_tmpl);
        assert(fake_home != NULL);
        char sshdir[700];
        snprintf(sshdir, sizeof(sshdir), "%s/.ssh", fake_home);
        assert(mkdir(sshdir, 0700) == 0);
        char idrsa[800];
        snprintf(idrsa, sizeof(idrsa), "%s/.ssh/id_rsa", fake_home);
        write_text(idrsa, "SECRET-KEY-MATERIAL-DO-NOT-LEAK\n");

        char prev_home[PATH_MAX] = {0};
        bool had_home = (getenv("HOME") != NULL);
        if (had_home) {
            snprintf(prev_home, sizeof(prev_home), "%s", getenv("HOME"));
        }
        setenv("HOME", fake_home, 1);

        char catcmd[900];
        snprintf(catcmd, sizeof(catcmd), "cat '%s'", idrsa);
        assert(run_sandbox(ws, catcmd, false, AI_SANDBOX_WORKSPACE_WRITE, &r));
        bool leaked = (r.stdout_buf != NULL &&
                       strstr(r.stdout_buf, "SECRET-KEY-MATERIAL") != NULL);
        coding_shell_result_free(&r);
        assert(!leaked); /* ~/.ssh is tmpfs-masked inside the sandbox */

        if (had_home) {
            setenv("HOME", prev_home, 1);
        } else {
            unsetenv("HOME");
        }
        char rmhome[800];
        snprintf(rmhome, sizeof(rmhome), "rm -rf '%s'", fake_home);
        int ign_home = system(rmhome);
        (void)ign_home;
        printf("[PASS] bwrap masks credential dirs (~/.ssh unreadable inside sandbox)\n");
    } else {
        if (require) {
            fprintf(stderr,
                    "[FAIL] PICO_SANDBOX_REQUIRE_BACKEND=1 but bwrap is unavailable; "
                    "network/tmpfs/mask runtime checks cannot run\n");
            return 1;
        }
        printf("[SKIP] bwrap not available — network/tmpfs/mask runtime checks skipped\n");
    }

    if (bwrap || landlock) {
        /* ---- 4. Filesystem semantics on the default backend ---- */
        /* READ_ONLY: read succeeds, write is blocked. */
        assert(run_sandbox(ws, "cat inside.txt", false, AI_SANDBOX_READ_ONLY, &r));
        assert(r.exit_code == 0);
        assert(r.stdout_buf && strstr(r.stdout_buf, "sandbox-runtime-probe") != NULL);
        coding_shell_result_free(&r);

        char ro_blocked[700];
        snprintf(ro_blocked, sizeof(ro_blocked), "%s/ro_blocked.txt", ws);
        assert(run_sandbox(ws, "touch ro_blocked.txt", false, AI_SANDBOX_READ_ONLY, &r));
        assert(r.exit_code != 0);
        assert(access(ro_blocked, F_OK) != 0);
        coding_shell_result_free(&r);

        /* WORKSPACE_WRITE: inside write succeeds, outside write is blocked. */
        char ws_created[700];
        snprintf(ws_created, sizeof(ws_created), "%s/ws_created.txt", ws);
        assert(run_sandbox(ws, "echo ok > ws_created.txt", false, AI_SANDBOX_WORKSPACE_WRITE, &r));
        assert(r.exit_code == 0);
        assert(access(ws_created, F_OK) == 0);
        coding_shell_result_free(&r);

        char outside[700];
        snprintf(outside, sizeof(outside), "%s/outside.txt", outdir);
        char evil[900];
        snprintf(evil, sizeof(evil), "echo bad > '%s'", outside);
        assert(run_sandbox(ws, evil, false, AI_SANDBOX_WORKSPACE_WRITE, &r));
        assert(r.exit_code != 0);
        assert(access(outside, F_OK) != 0);
        coding_shell_result_free(&r);
        printf("[PASS] default backend enforces READ_ONLY / WORKSPACE_WRITE boundaries\n");

        /* DANGER_FULL_ACCESS: the outside write now succeeds (escape hatch works). */
        assert(run_sandbox(ws, evil, false, AI_SANDBOX_DANGER_FULL_ACCESS, &r));
        assert(r.exit_code == 0);
        assert(access(outside, F_OK) == 0);
        coding_shell_result_free(&r);
        unlink(outside);
        printf("[PASS] DANGER_FULL_ACCESS permits unrestricted writes (escape hatch)\n");
    } else {
        if (require) {
            fprintf(stderr,
                    "[FAIL] PICO_SANDBOX_REQUIRE_BACKEND=1 but no sandbox backend "
                    "(bwrap/landlock) is available; filesystem semantics cannot run\n");
            return 1;
        }
        printf("[SKIP] no sandbox backend (bwrap/landlock) — filesystem semantics skipped\n");
    }

    /* Cleanup. */
    char rm[700];
    snprintf(rm, sizeof(rm), "rm -rf '%s' '%s'", ws, outdir);
    int ign = system(rm);
    (void)ign;

    printf("ALL SANDBOX RUNTIME TESTS PASSED (bwrap=%d landlock=%d)\n", bwrap ? 1 : 0,
           landlock ? 1 : 0);
    return 0;
}