#include "cli/session/coding_session_priv.h"

#include "cli/session/coding_session_store.h"
#include "cli/session/coding_session_store_internal.h"
#include "application/ai/config_provider.h"
#include "common/db.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/model/provider.h"
#include "services/ai/runtime/loop.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    pico_cli_session_meta_t meta;
    int64_t                 mtime_ns;
} session_list_entry_t;

static int
cmp_session_entry_desc(const void* a, const void* b)
{
    const session_list_entry_t* sa = (const session_list_entry_t*)a;
    const session_list_entry_t* sb = (const session_list_entry_t*)b;
    if (sa->meta.updated_at != sb->meta.updated_at) {
        return (sb->meta.updated_at > sa->meta.updated_at) ? 1 : -1;
    }
    if (sa->meta.updated_at_ms != sb->meta.updated_at_ms) {
        return (sb->meta.updated_at_ms > sa->meta.updated_at_ms) ? 1 : -1;
    }
    if (sa->mtime_ns != sb->mtime_ns) {
        return (sb->mtime_ns > sa->mtime_ns) ? 1 : -1;
    }
    return strcmp(sb->meta.id, sa->meta.id);
}

int
pico_cli_session_list(const char*              workspace_root_filter,
                      pico_cli_session_meta_t* out_items,
                      size_t                   max_items)
{
    if (!out_items || max_items == 0) {
        return 0;
    }
    if (pico_cli_store_ready()) {
        /* SQLite store is authoritative: no legacy JSON fallback once ready
         * (prevents deleted sessions from resurrecting via stale files). */
        return pico_cli_store_list(workspace_root_filter, out_items, max_items);
    }
    char dir[PATH_MAX];
    if (!pico_cs_get_session_dir(dir, sizeof(dir))) {
        return 0;
    }
    DIR* d = opendir(dir);
    if (!d) {
        return 0;
    }

    size_t                all_cap = 32;
    size_t                all_cnt = 0;
    session_list_entry_t* all =
        (session_list_entry_t*)calloc(all_cap, sizeof(session_list_entry_t));
    if (!all) {
        closedir(d);
        return 0;
    }

    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        size_t nlen = strlen(ent->d_name);
        if (nlen <= 5 || strcmp(ent->d_name + nlen - 5, ".json") != 0) {
            continue;
        }
        if (nlen > 9 && strcmp(ent->d_name + nlen - 9, ".ext.json") == 0) {
            continue;
        }
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name) >= (int)sizeof(full)) {
            continue;
        }
        struct stat fst;
        int64_t     mtime_ns = 0;
        if (stat(full, &fst) == 0) {
            mtime_ns = (int64_t)fst.st_mtim.tv_sec * 1000000000LL + (int64_t)fst.st_mtim.tv_nsec;
        }
        size_t raw_len = 0;
        char*  raw = pico_cs_read_file_limited(full, 16 * 1024 * 1024, &raw_len, NULL);
        if (!raw) {
            continue;
        }
        csilk_json_t* root = csilk_json_parse(raw);
        free(raw);
        if (!root || !csilk_json_is_object(root)) {
            csilk_json_free(root);
            continue;
        }
        pico_cli_session_meta_t meta;
        pico_cs_parse_session_meta(root, &meta);
        csilk_json_free(root);
        if (!meta.id[0]) {
            continue;
        }
        if (workspace_root_filter && workspace_root_filter[0] &&
            strcmp(meta.workspace_root, workspace_root_filter) != 0) {
            continue;
        }
        if (all_cnt >= all_cap) {
            size_t ncap = all_cap * 2;
            session_list_entry_t* na = (session_list_entry_t*)realloc(
                all, ncap * sizeof(session_list_entry_t));
            if (!na) {
                break;
            }
            all = na;
            all_cap = ncap;
        }
        all[all_cnt].meta = meta;
        all[all_cnt].mtime_ns = mtime_ns;
        all_cnt++;
    }
    closedir(d);

    qsort(all, all_cnt, sizeof(session_list_entry_t), cmp_session_entry_desc);
    size_t take = (all_cnt < max_items) ? all_cnt : max_items;
    for (size_t i = 0; i < take; i++) {
        out_items[i] = all[i].meta;
    }
    free(all);
    return (int)take;
}

int
pico_cli_session_find_latest(const char* workspace_root, char* out_id, size_t cap)
{
    if (!out_id || cap == 0) {
        return -1;
    }
    out_id[0] = '\0';
    pico_cli_session_meta_t latest;
    int n = pico_cli_session_list(workspace_root, &latest, 1);
    if (n <= 0) {
        return -1;
    }
    return snprintf(out_id, cap, "%s", latest.id) < (int)cap ? 0 : -1;
}

/* -------------------------------------------------------------------------- */
/* Persistent input history (SQLite cli_input_history; legacy JSONL fallback) */
/* -------------------------------------------------------------------------- */

bool
pico_cli_history_file_path(char* out, size_t cap)
{
    const char* env_file = getenv("PICO_AGENT_HISTORY_FILE");
    if (env_file && env_file[0]) {
        return snprintf(out, cap, "%s", env_file) < (int)cap;
    }
    const char* env_sdir = getenv("PICO_AGENT_SESSION_DIR");
    if (env_sdir && env_sdir[0]) {
        return snprintf(out, cap, "%s/history.jsonl", env_sdir) < (int)cap;
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        return snprintf(out, cap, "%s/.pico-agent/history.jsonl", home) < (int)cap;
    }
    return snprintf(out, cap, "/tmp/pico-agent-history.jsonl") < (int)cap;
}

size_t
pico_cli_history_load(char** out_items, size_t max_items)
{
    if (!out_items || max_items == 0) {
        return 0;
    }
    if (pico_cli_store_ready()) {
        /* SQLite store is authoritative: no legacy JSONL fallback once ready. */
        return pico_cli_store_history_load(out_items, max_items);
    }
    char path[PATH_MAX];
    if (!pico_cli_history_file_path(path, sizeof(path))) {
        return 0;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return 0;
    }
    size_t cap = max_items;
    char** ring = (char**)calloc(cap, sizeof(char*));
    if (!ring) {
        fclose(fp);
        return 0;
    }
    size_t count = 0;
    char*  line = NULL;
    size_t lcap = 0;
    ssize_t n;
    while ((n = getline(&line, &lcap, fp)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0) {
            continue;
        }
        csilk_json_t* obj = csilk_json_parse(line);
        const char*   txt = obj ? csilk_json_get_string(obj, "text") : NULL;
        if (txt && txt[0]) {
            if (count > 0 && strcmp(ring[(count - 1) % cap], txt) == 0) {
                csilk_json_free(obj);
                continue;
            }
            size_t slot = count % cap;
            free(ring[slot]);
            ring[slot] = strdup(txt);
            if (ring[slot]) {
                count++;
            }
        }
        csilk_json_free(obj);
    }
    free(line);
    fclose(fp);

    size_t take = count < cap ? count : cap;
    size_t start = count > cap ? (count - cap) : 0;
    for (size_t i = 0; i < take; i++) {
        out_items[i] = ring[(start + i) % cap];
        ring[(start + i) % cap] = NULL;
    }
    for (size_t i = 0; i < cap; i++) {
        free(ring[i]);
    }
    free(ring);
    return take;
}

int
pico_cli_history_append(const char* line)
{
    if (!line || !line[0]) {
        return 0;
    }
    if (pico_cli_store_ready()) {
        /* SQLite store is authoritative: no legacy JSONL fallback once ready. */
        return pico_cli_store_history_append(line);
    }
    char path[PATH_MAX];
    if (!pico_cli_history_file_path(path, sizeof(path))) {
        return -1;
    }
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char* slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
        (void)pico_cs_ensure_dir_recursive(dir, 0700);
    }
    csilk_json_t* obj = csilk_json_object();
    csilk_json_add_string(obj, "text", line);
    size_t jlen = 0;
    char*  json = csilk_json_serialize(obj, &jlen);
    csilk_json_free(obj);
    if (!json || jlen == 0) {
        free(json);
        return -1;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) {
        free(json);
        return -1;
    }
    (void)flock(fd, LOCK_EX);
    ssize_t w1 = write(fd, json, jlen);
    ssize_t w2 = write(fd, "\n", 1);
    (void)flock(fd, LOCK_UN);
    close(fd);
    free(json);
    return (w1 == (ssize_t)jlen && w2 == 1) ? 0 : -1;
}
