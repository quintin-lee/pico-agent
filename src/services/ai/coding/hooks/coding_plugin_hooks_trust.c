#include "services/ai/coding/hooks/coding_plugin_hooks_priv.h"

#include "csilk/csilk.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static char*
read_capped(const char* path, size_t max_bytes)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return NULL;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    char* buf = (char*)malloc(max_bytes + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = fread(buf, 1, max_bytes, fp);
    fclose(fp);
    buf[n] = '\0';
    return buf;
}

char*
coding_plugin_hook_trust_path(const char* home)
{
    if (!home || !home[0]) {
        return NULL;
    }
    size_t need = strlen(home) + 40;
    char*  p = (char*)malloc(need);
    if (p) {
        snprintf(p, need, "%s/plugins/hook_trust.json", home);
    }
    return p;
}

void
coding_plugin_hook_trust_free(coding_plugin_hook_trust_map_t* map)
{
    if (map) {
        memset(map, 0, sizeof(*map));
    }
}

bool
coding_plugin_hook_trust_load(const char* home, coding_plugin_hook_trust_map_t* out)
{
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    char* path = coding_plugin_hook_trust_path(home);
    if (!path) {
        return false;
    }
    char* raw = read_capped(path, 262144);
    free(path);
    if (!raw) {
        return true; /* missing or unreadable => empty trust map */
    }
    csilk_json_t* obj = csilk_json_parse(raw);
    free(raw);
    if (!obj || !csilk_json_is_object(obj)) {
        csilk_json_free(obj);
        return true;
    }
    size_t nk = csilk_json_object_size(obj);
    for (size_t i = 0; i < nk && out->count < CODING_PLUGIN_HOOK_MAX_TRUST; i++) {
        const char* key = csilk_json_object_key(obj, i);
        const csilk_json_t* val = csilk_json_object_val(obj, i);
        if (!key || !key[0] || !val || !csilk_json_is_string(val)) {
            continue;
        }
        const char* hash = csilk_json_string_value(val);
        if (!hash || strlen(hash) != 64) {
            continue;
        }
        snprintf(out->ids[out->count], sizeof(out->ids[out->count]), "%s", key);
        snprintf(out->hashes[out->count], sizeof(out->hashes[out->count]), "%s", hash);
        out->count++;
    }
    csilk_json_free(obj);
    return true;
}

bool
coding_plugin_hook_trust_is_trusted(const coding_plugin_hook_trust_map_t* map,
                                    const char*                          plugin_id,
                                    const char*                          hash)
{
    if (!map || !plugin_id || !hash) {
        return false;
    }
    for (size_t i = 0; i < map->count; i++) {
        if (strcmp(map->ids[i], plugin_id) == 0 && strcmp(map->hashes[i], hash) == 0) {
            return true;
        }
    }
    return false;
}

static bool
trust_map_save(const char* home, const coding_plugin_hook_trust_map_t* map)
{
    char* path = coding_plugin_hook_trust_path(home);
    if (!path) {
        return false;
    }
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s/plugins", home);
    if (coding_plugin_hook_mkdir_p(dir) != 0) {
        free(path);
        return false;
    }
    csilk_json_t* obj = csilk_json_object();
    for (size_t i = 0; i < map->count; i++) {
        csilk_json_add_string(obj, map->ids[i], map->hashes[i]);
    }
    size_t len = 0;
    char*  raw = csilk_json_serialize(obj, &len);
    csilk_json_free(obj);
    bool ok = raw && coding_plugin_hook_write_atomic(path, raw, len, NULL, 0);
    free(raw);
    free(path);
    return ok;
}

bool
coding_plugin_hook_trust_set(const char* home, const char* plugin_id, const char* hash)
{
    if (!home || !plugin_id || !plugin_id[0] || !hash || strlen(hash) != 64) {
        return false;
    }
    coding_plugin_hook_trust_map_t map;
    memset(&map, 0, sizeof(map));
    if (!coding_plugin_hook_trust_load(home, &map)) {
        return false;
    }
    bool found = false;
    for (size_t i = 0; i < map.count; i++) {
        if (strcmp(map.ids[i], plugin_id) == 0) {
            snprintf(map.hashes[i], sizeof(map.hashes[i]), "%s", hash);
            found = true;
            break;
        }
    }
    if (!found) {
        if (map.count >= CODING_PLUGIN_HOOK_MAX_TRUST) {
            return false;
        }
        snprintf(map.ids[map.count], sizeof(map.ids[map.count]), "%s", plugin_id);
        snprintf(map.hashes[map.count], sizeof(map.hashes[map.count]), "%s", hash);
        map.count++;
    }
    return trust_map_save(home, &map);
}

bool
coding_plugin_hook_trust_remove(const char* home, const char* plugin_id)
{
    if (!home || !plugin_id || !plugin_id[0]) {
        return false;
    }
    coding_plugin_hook_trust_map_t map;
    memset(&map, 0, sizeof(map));
    if (!coding_plugin_hook_trust_load(home, &map)) {
        return false;
    }
    bool found = false;
    for (size_t i = 0; i < map.count; i++) {
        if (strcmp(map.ids[i], plugin_id) == 0) {
            found = true;
            for (size_t j = i; j + 1 < map.count; j++) {
                memcpy(map.ids[j], map.ids[j + 1], sizeof(map.ids[j]));
                memcpy(map.hashes[j], map.hashes[j + 1], sizeof(map.hashes[j]));
            }
            map.count--;
            break;
        }
    }
    if (!found) {
        return true;
    }
    return trust_map_save(home, &map);
}

/* -------------------------------------------------------------------------- */
/* Discovery                                                                  */
/* -------------------------------------------------------------------------- */

void
coding_plugin_hook_status_free(coding_plugin_hook_status_t* st)
{
    if (st) {
        memset(st, 0, sizeof(*st));
    }
}

void
coding_plugin_hook_status_list_free(coding_plugin_hook_status_t* sts, size_t n)
{
    (void)n;
    free(sts);
}

static int
cmp_string(const void* a, const void* b)
{
    return strcmp(*(const char* const*)a, *(const char* const*)b);
}

static void
build_events_csv(coding_plugin_hook_list_t* list, char* out, size_t cap)
{
    const char* events[64];
    size_t      ne = 0;
    for (size_t i = 0; i < list->count && ne < 64; i++) {
        bool dup = false;
        for (size_t j = 0; j < ne; j++) {
            if (strcmp(events[j], list->items[i].event) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            events[ne++] = list->items[i].event;
        }
    }
    qsort(events, ne, sizeof(events[0]), cmp_string);
    size_t oi = 0;
    if (cap > 0) {
        out[0] = '\0';
    }
    for (size_t i = 0; i < ne && oi + 1 < cap; i++) {
        int n = snprintf(out + oi, cap - oi, "%s%s", i ? "," : "", events[i]);
        if (n <= 0 || oi + (size_t)n >= cap) {
            break;
        }
        oi += (size_t)n;
    }
}

static int
scan_one_status(const char* home,
                const char* pdir,
                const char* dirname,
                const coding_plugin_hook_trust_map_t* map,
                coding_plugin_hook_status_t* st)
{
    (void)home;
    memset(st, 0, sizeof(*st));
    char plugin_name[CODING_PLUGIN_HOOK_NAME_CAP] = {0};
    char marketplace[64] = {0};
    char plugin_id[CODING_PLUGIN_HOOK_PATH_CAP] = {0};
    char err[128] = {0};
    coding_plugin_hook_list_t list;
    memset(&list, 0, sizeof(list));
    snprintf(plugin_id, sizeof(plugin_id), "%.*s@local",
             (int)(sizeof(plugin_id) - sizeof("@local")), dirname);
    if (!coding_plugin_hook_scan_with_meta(pdir,
                                           plugin_id,
                                           &list,
                                           plugin_name,
                                           sizeof(plugin_name),
                                           marketplace,
                                           sizeof(marketplace),
                                           err,
                                           sizeof(err))) {
        coding_plugin_hook_list_free(&list);
        return -1;
    }
    if (list.count == 0) {
        coding_plugin_hook_list_free(&list);
        return 0;
    }
    char* hash = coding_plugin_hook_set_hash(list.items, list.count);
    if (!hash) {
        coding_plugin_hook_list_free(&list);
        return -1;
    }
    snprintf(st->plugin, sizeof(st->plugin), "%.*s", (int)(sizeof(st->plugin) - 1), dirname);
    snprintf(st->marketplace, sizeof(st->marketplace), "%s", marketplace[0] ? marketplace : "local");
    snprintf(st->plugin_id, sizeof(st->plugin_id), "%.*s@%.*s",
             (int)(sizeof(st->plugin_id) - sizeof(st->marketplace) - 1), dirname,
             (int)(sizeof(st->marketplace) - 1), st->marketplace);
    st->hook_count = list.count;
    build_events_csv(&list, st->events, sizeof(st->events));
    snprintf(st->hash, sizeof(st->hash), "%s", hash);
    st->trusted = coding_plugin_hook_trust_is_trusted(map, st->plugin_id, hash);
    free(hash);
    coding_plugin_hook_list_free(&list);
    return 1;
}

bool
coding_plugin_hook_discover(const char*                   home,
                            coding_plugin_hook_status_t** out_statuses,
                            size_t*                       out_count)
{
    if (!out_statuses || !out_count) {
        return false;
    }
    *out_statuses = NULL;
    *out_count = 0;
    if (!home || !home[0]) {
        return true;
    }
    char dirbuf[1024];
    snprintf(dirbuf, sizeof(dirbuf), "%s/plugins", home);
    DIR* d = opendir(dirbuf);
    if (!d) {
        return true;
    }
    coding_plugin_hook_trust_map_t map;
    memset(&map, 0, sizeof(map));
    (void)coding_plugin_hook_trust_load(home, &map);
    coding_plugin_hook_status_t* arr = NULL;
    size_t count = 0;
    size_t cap = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.' || strchr(ent->d_name, '@')) {
            continue;
        }
        char pdir[1024];
        if (snprintf(pdir, sizeof(pdir), "%s/%s", dirbuf, ent->d_name) >= (int)sizeof(pdir)) {
            continue;
        }
        struct stat st;
        if (stat(pdir, &st) != 0 || !S_ISDIR(st.st_mode)) {
            continue;
        }
        coding_plugin_hook_status_t one;
        if (scan_one_status(home, pdir, ent->d_name, &map, &one) != 1) {
            continue;
        }
        if (count == cap) {
            size_t ncap = cap ? cap * 2 : 4;
            coding_plugin_hook_status_t* na =
                (coding_plugin_hook_status_t*)realloc(arr, ncap * sizeof(*na));
            if (!na) {
                break;
            }
            arr = na;
            cap = ncap;
        }
        arr[count++] = one;
    }
    closedir(d);
    *out_statuses = arr;
    *out_count = count;
    return true;
}

void
coding_plugin_hook_trust_ensure_migrated(const char* home)
{
    if (!home || !home[0]) {
        return;
    }
    char dir[1024], marker[1100];
    snprintf(dir, sizeof(dir), "%s/plugins", home);
    snprintf(marker, sizeof(marker), "%s/.hook_trust_migrated", dir);
    if (access(marker, F_OK) == 0) {
        return;
    }
    if (coding_plugin_hook_mkdir_p(dir) != 0) {
        return;
    }
    coding_plugin_hook_status_t* sts = NULL;
    size_t n = 0;
    if (coding_plugin_hook_discover(home, &sts, &n)) {
        for (size_t i = 0; i < n; i++) {
            if (!sts[i].trusted) {
                (void)coding_plugin_hook_trust_set(home, sts[i].plugin_id, sts[i].hash);
            }
        }
        coding_plugin_hook_status_list_free(sts, n);
    }
    (void)coding_plugin_hook_write_atomic(marker, "1\n", 2, NULL, 0);
}

int
coding_plugin_hook_trust_plugin(const char*                  home,
                                const char*                  spec,
                                bool                         trust,
                                coding_plugin_hook_status_t* out,
                                char*                        err_buf,
                                size_t                       err_cap)
{
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!home || !spec || !spec[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "plugin spec is required");
        }
        return -1;
    }
    coding_plugin_hook_status_t* sts = NULL;
    size_t n = 0;
    if (!coding_plugin_hook_discover(home, &sts, &n)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to scan installed plugins");
        }
        return -1;
    }
    const coding_plugin_hook_status_t* match = NULL;
    int matches = 0;
    for (size_t i = 0; i < n; i++) {
        if (strcmp(sts[i].plugin_id, spec) == 0 || strcmp(sts[i].plugin, spec) == 0) {
            match = &sts[i];
            matches++;
        }
    }
    if (matches == 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "plugin '%s' has no hooks (or is not installed)", spec);
        }
        coding_plugin_hook_status_list_free(sts, n);
        return -1;
    }
    if (matches > 1) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "plugin '%s' matches multiple marketplaces; use plugin@marketplace", spec);
        }
        coding_plugin_hook_status_list_free(sts, n);
        return -1;
    }
    coding_plugin_hook_status_t result = *match;
    if (trust) {
        if (!coding_plugin_hook_trust_set(home, result.plugin_id, result.hash)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "failed to save hook trust");
            }
            coding_plugin_hook_status_list_free(sts, n);
            return -1;
        }
        result.trusted = true;
    } else {
        if (!coding_plugin_hook_trust_remove(home, result.plugin_id)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "failed to update hook trust");
            }
            coding_plugin_hook_status_list_free(sts, n);
            return -1;
        }
        result.trusted = false;
    }
    if (out) {
        *out = result;
    }
    coding_plugin_hook_status_list_free(sts, n);
    return 0;
}
