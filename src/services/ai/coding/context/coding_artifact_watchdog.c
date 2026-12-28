/**
 * @file coding_artifact_watchdog.c
 * @brief Global artifact storage watchdog (JeikCode artifact_watchdog port).
 *
 * Enforces a global capacity ceiling across every per-session artifact
 * directory: reactive LRU eviction above the hard ceiling plus periodic
 * maintenance (oldest-30% eviction + orphan directory cleanup). Invocation
 * is lazy and throttled (one pass per hour) from the store hot path; there
 * is no background thread.
 */
#include "services/ai/coding/context/coding_artifact_watchdog.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define AW_MAX_FILES_PER_DIR 4096
#define AW_MAX_SESSION_DIRS 8192
#define AW_EVICT_BATCH 64 /* files considered per eviction round */

typedef struct {
    char     path[PATH_MAX];
    off_t    size;
    time_t   mtime;
} aw_file_t;

typedef struct {
    char path[PATH_MAX];
} aw_dir_t;

static pthread_mutex_t s_aw_lock = PTHREAD_MUTEX_INITIALIZER;
static time_t          s_aw_last_run = 0; /* epoch seconds of last pass */
static long            s_aw_interval_sec = 0; /* 0 => use default */

static long
aw_interval_sec(void)
{
    if (s_aw_interval_sec > 0) {
        return s_aw_interval_sec;
    }
    const char* env = getenv("PICO_AGENT_ARTIFACT_WATCHDOG_INTERVAL_SEC");
    if (env && env[0]) {
        long v = strtol(env, NULL, 10);
        if (v > 0) {
            return v;
        }
    }
    return CODING_ARTIFACT_WATCHDOG_INTERVAL_SEC;
}

/* Artifact root: same resolution as coding_artifact_session_dir. */
static bool
aw_root(char* out, size_t cap)
{
    const char* base = getenv("PICO_AGENT_ARTIFACT_DIR");
    if (!base || !base[0]) {
        base = "/tmp/pico-agent-artifacts";
    }
    return snprintf(out, cap, "%s", base) < (int)cap;
}

/* Collect regular *.out files of one session dir (bounded). */
static size_t
aw_collect_files(const char* dir, aw_file_t* files, size_t max, uint64_t* total_bytes)
{
    DIR*         d = opendir(dir);
    size_t       count = 0;
    if (!d) {
        return 0;
    }
    struct dirent* ent = NULL;
    while ((ent = readdir(d)) != NULL && count < max) {
        const char* name = ent->d_name;
        if (!name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        size_t nl = strlen(name);
        if (nl <= 4 || strcmp(name + nl - 4, ".out") != 0) {
            continue;
        }
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir, name) >= (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        snprintf(files[count].path, sizeof(files[count].path), "%s", full);
        files[count].size = st.st_size;
        files[count].mtime = st.st_mtime;
        *total_bytes += (uint64_t)st.st_size;
        count++;
    }
    closedir(d);
    return count;
}

/* Collect session directories directly under the artifact root (one level). */
static size_t
aw_collect_dirs(const char* root, aw_dir_t* dirs, size_t max)
{
    DIR*         d = opendir(root);
    size_t       count = 0;
    if (!d) {
        return 0;
    }
    struct dirent* ent = NULL;
    while ((ent = readdir(d)) != NULL && count < max) {
        const char* name = ent->d_name;
        if (!name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", root, name) >= (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode)) {
            continue;
        }
        snprintf(dirs[count].path, sizeof(dirs[count].path), "%s", full);
        count++;
    }
    closedir(d);
    return count;
}

/* Evict oldest files (by mtime) until `target_bytes` remaining or exhausted.
 * Returns bytes freed. */
static long long
aw_evict_dir(aw_file_t* files, size_t count, uint64_t* total_bytes, uint64_t target_bytes)
{
    long long freed = 0;
    if (*total_bytes <= target_bytes) {
        return 0;
    }
    for (size_t round = 0; round < AW_EVICT_BATCH && count > 0 && *total_bytes > target_bytes;
         round++) {
        size_t oldest = 0;
        for (size_t i = 1; i < count; i++) {
            if (files[i].mtime < files[oldest].mtime) {
                oldest = i;
            }
        }
        if (unlink(files[oldest].path) == 0) {
            freed += (long long)files[oldest].size;
            if (*total_bytes >= (uint64_t)files[oldest].size) {
                *total_bytes -= (uint64_t)files[oldest].size;
            } else {
                *total_bytes = 0;
            }
        }
        files[oldest] = files[count - 1];
        count--;
    }
    return freed;
}

long long
coding_artifact_watchdog_run_once(time_t now_ts)
{
    if (now_ts == 0) {
        now_ts = time(NULL);
    }
    char root[PATH_MAX];
    if (!aw_root(root, sizeof(root))) {
        return 0;
    }

    /* Heap-allocate the bounded scan buffers: aw_file_t/aw_dir_t embed
     * PATH_MAX path fields, so stack allocation would exceed the default
     * thread stack (tens of MB). */
    aw_dir_t* dirs = (aw_dir_t*)calloc(AW_MAX_SESSION_DIRS, sizeof(aw_dir_t));
    aw_file_t* files = (aw_file_t*)calloc(AW_MAX_FILES_PER_DIR, sizeof(aw_file_t));
    if (!dirs || !files) {
        free(dirs);
        free(files);
        return 0;
    }
    size_t dir_count = aw_collect_dirs(root, dirs, AW_MAX_SESSION_DIRS);

    uint64_t global_total = 0;
    uint64_t dir_total = 0;

    /* Pass 1: measure the global footprint across all session dirs. */
    for (size_t i = 0; i < dir_count; i++) {
        dir_total = 0;
        (void)aw_collect_files(dirs[i].path, files, AW_MAX_FILES_PER_DIR, &dir_total);
        global_total += dir_total;
    }

    long long freed = 0;

    /* Reactive eviction: above the hard ceiling, evict globally oldest files
     * until under the target. Simplest correct strategy: per-dir LRU toward a
     * proportional share is complex; instead evict per-dir oldest until the
     * running global total drops under target. */
    if (global_total > CODING_ARTIFACT_GLOBAL_MAX_BYTES) {
        uint64_t remaining = global_total;
        for (size_t i = 0; i < dir_count && remaining > CODING_ARTIFACT_GLOBAL_TARGET_BYTES;
             i++) {
            dir_total = 0;
            size_t   n = aw_collect_files(dirs[i].path, files, AW_MAX_FILES_PER_DIR, &dir_total);
            long long d_freed = aw_evict_dir(files, n, &dir_total, 0);
            if (d_freed > 0) {
                freed += d_freed;
                if (remaining >= (uint64_t)d_freed) {
                    remaining -= (uint64_t)d_freed;
                } else {
                    remaining = 0;
                }
            }
        }
    }

    /* Periodic maintenance (oldest-30% eviction + orphan dir cleanup) runs on
     * the maintenance interval (default 3 days), NOT on every hourly pass.
     * The last maintenance timestamp is derived from a sidecar mtime file so
     * it survives process restarts. */
    char stamp[PATH_MAX + 32];
    if (snprintf(stamp, sizeof(stamp), "%s/.watchdog-last", root) < (int)sizeof(stamp)) {
        struct stat sst;
        bool        due = true;
        if (stat(stamp, &sst) == 0) {
            due = (now_ts - sst.st_mtime) >= aw_interval_sec();
        }
        if (due) {
            for (size_t i = 0; i < dir_count; i++) {
                dir_total = 0;
                size_t    n = aw_collect_files(dirs[i].path, files, AW_MAX_FILES_PER_DIR,
                                           &dir_total);
                /* Drop the oldest ~30% but always keep at least one file per
                 * session dir (integer division would otherwise wipe small
                 * dirs entirely: n=2 => 2/10*7 = 0). */
                size_t drop = n * 3 / 10;
                if (drop == 0 && n > 1) {
                    drop = 1;
                }
                if (drop >= n) {
                    drop = (n > 0) ? n - 1 : 0;
                }
                for (size_t d = 0; d < drop; d++) {
                    size_t oldest = 0;
                    for (size_t j = 1; j < n - d; j++) {
                        if (files[j].mtime < files[oldest].mtime) {
                            oldest = j;
                        }
                    }
                    (void)unlink(files[oldest].path);
                    files[oldest] = files[n - d - 1];
                }
                (void)rmdir(dirs[i].path); /* orphan cleanup: no-op when non-empty */
            }
            (void)close(open(stamp, O_WRONLY | O_CREAT | O_TRUNC, 0600));
        }
    }

    free(dirs);
    free(files);
    return freed;
}

long long
coding_artifact_watchdog_maybe_run(void)
{
    time_t now = time(NULL);
    pthread_mutex_lock(&s_aw_lock);
    if (s_aw_last_run != 0 && now - s_aw_last_run < 3600) {
        pthread_mutex_unlock(&s_aw_lock);
        return 0; /* hourly throttle */
    }
    s_aw_last_run = now;
    pthread_mutex_unlock(&s_aw_lock);
    return coding_artifact_watchdog_run_once(now);
}

void
coding_artifact_watchdog_reset(void)
{
    pthread_mutex_lock(&s_aw_lock);
    s_aw_last_run = 0;
    s_aw_interval_sec = 0;
    pthread_mutex_unlock(&s_aw_lock);
}