#include "services/ai/coding/context/coding_artifact.h"
#include "services/ai/coding/context/coding_artifact_watchdog.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static void
write_file(const char* path, const char* content)
{
    FILE* f = fopen(path, "w");
    assert(f != NULL);
    fputs(content, f);
    fclose(f);
}

static bool
exists(const char* path)
{
    return access(path, F_OK) == 0;
}

static void
set_mtime(const char* path, time_t mtime)
{
    struct timeval tv[2];
    tv[0].tv_sec = mtime;
    tv[0].tv_usec = 0;
    tv[1].tv_sec = mtime;
    tv[1].tv_usec = 0;
    assert(utimes(path, tv) == 0);
}

int
main(void)
{
    char tmpl[] = "/tmp/pico-aw-test-XXXXXX";
    char* root = mkdtemp(tmpl);
    assert(root != NULL);
    setenv("PICO_AGENT_ARTIFACT_DIR", root, 1);
    coding_artifact_watchdog_reset();

    /* 1. Empty root: pass is a no-op. */
    long long freed = coding_artifact_watchdog_run_once(1000000);
    assert(freed == 0);
    printf("[PASS] empty root no-op\n");

    /* 2. Under the ceiling: no reactive eviction (the 2 GiB hard ceiling is
     *    not materializable in unit tests); verify the periodic maintenance
     *    path instead. Test 1 already wrote the interval stamp, so clear it
     *    to make maintenance due. */
    char stamp0[PATH_MAX + 32];
    snprintf(stamp0, sizeof(stamp0), "%s/.watchdog-last", root);
    (void)unlink(stamp0);
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/u0-s1", root);
    assert(mkdir(dir, 0700) == 0);
    char f_old[PATH_MAX + 32];
    char f_new[PATH_MAX + 32];
    snprintf(f_old, sizeof(f_old), "%s/aaaa.out", dir);
    snprintf(f_new, sizeof(f_new), "%s/bbbb.out", dir);
    write_file(f_old, "old");
    write_file(f_new, "new");
    set_mtime(f_old, 1000);
    set_mtime(f_new, 2000);

    /* Periodic maintenance runs when the stamp is absent (first run): the
     * oldest 30% of 2 files => keep = 2/10*7 = 1, so the oldest is dropped. */
    freed = coding_artifact_watchdog_run_once(2000000);
    assert(!exists(f_old)); /* oldest dropped by the 30% maintenance rule */
    assert(exists(f_new));
    printf("[PASS] periodic maintenance drops oldest 30%%\n");

    /* 3. Second run within the interval: maintenance must NOT re-run (stamp
     *    file written by the first run); files are untouched. */
    write_file(f_new, "newer");
    set_mtime(f_new, 3000);
    freed = coding_artifact_watchdog_run_once(2000000 + 60); /* +60s < interval */
    assert(exists(f_new));
    printf("[PASS] maintenance interval respected\n");

    /* 4. Orphan empty dir cleanup: maintenance rmdir's emptied session dirs. */
    char empty_dir[PATH_MAX];
    snprintf(empty_dir, sizeof(empty_dir), "%s/u0-s2", root);
    assert(mkdir(empty_dir, 0700) == 0);
    /* Force maintenance due again by removing the stamp. */
    char stamp[PATH_MAX + 32];
    snprintf(stamp, sizeof(stamp), "%s/.watchdog-last", root);
    assert(unlink(stamp) == 0);
    freed = coding_artifact_watchdog_run_once(3000000);
    assert(!exists(empty_dir)); /* orphan dir removed */
    printf("[PASS] orphan dir cleanup\n");

    /* 5. maybe_run hourly throttle: first call runs, immediate second call
     *    is throttled to 0. */
    coding_artifact_watchdog_reset();
    long long r1 = coding_artifact_watchdog_maybe_run();
    long long r2 = coding_artifact_watchdog_maybe_run();
    (void)r1;
    assert(r2 == 0); /* throttled within the hour */
    printf("[PASS] maybe_run hourly throttle\n");

    /* 6. Real store + watchdog integration: storing artifacts keeps working
     *    with the watchdog hook in place. */
    char id[CODING_ARTIFACT_ID_HEX + 1];
    char path[PATH_MAX];
    bool ok = coding_artifact_store(0, 9, "watchdog integration payload", 29, id, sizeof(id),
                                    path, sizeof(path));
    assert(ok);
    assert(exists(path));
    printf("[PASS] store integration with watchdog hook\n");

    printf("ALL artifact-watchdog tests PASSED\n");
    return 0;
}