/**
 * @file test_ai_plugin_hook_trust_units.c
 * @brief Unit tests for plugin-shipped hooks content-hash trust: hook set hash,
 *        trust-map persistence, migration, CC hook discovery and trusted merge.
 */
#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/hooks/coding_plugin_hooks.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
write_file(const char* path, const char* text)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    fputs(text, fp);
    fclose(fp);
}

static char*
read_file(const char* path)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    char* buf = (char*)malloc((size_t)sz + 1);
    assert(buf != NULL);
    size_t n = fread(buf, 1, (size_t)sz, fp);
    buf[n] = '\0';
    fclose(fp);
    return buf;
}

static void
mkdir_p(const char* path)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0700);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0700);
}

static void
plug_dir(const char* home, const char* id, char* out, size_t cap)
{
    snprintf(out, cap, "%s/plugins/%s", home, id);
    mkdir_p(out);
}

static void
test_hook_set_hash(void)
{
    char idbuf[128];
    coding_plugin_hook_id("sample", "local", idbuf, sizeof(idbuf));
    assert(strcmp(idbuf, "sample@local") == 0);
    coding_plugin_hook_id("sample", NULL, idbuf, sizeof(idbuf));
    assert(strcmp(idbuf, "sample@local") == 0);

    coding_plugin_hook_t a[2];
    memset(a, 0, sizeof(a));
    snprintf(a[0].event, sizeof(a[0].event), "pre_tool_use");
    snprintf(a[0].matcher, sizeof(a[0].matcher), "shell_exec");
    snprintf(a[0].command, sizeof(a[0].command), "echo a");
    a[0].timeout_ms = 5000;
    snprintf(a[1].event, sizeof(a[1].event), "stop");
    snprintf(a[1].command, sizeof(a[1].command), "echo b");

    char* h1 = coding_plugin_hook_set_hash(a, 2);
    char* h2 = coding_plugin_hook_set_hash(a, 2);
    assert(h1 && h2 && strlen(h1) == 64 && strcmp(h1, h2) == 0);
    free(h2);

    /* Order independent and timeout insensitive. */
    coding_plugin_hook_t rev[2];
    rev[0] = a[1];
    rev[1] = a[0];
    rev[1].timeout_ms = 9999;
    char* h3 = coding_plugin_hook_set_hash(rev, 2);
    assert(h3 && strcmp(h1, h3) == 0);
    free(h3);

    /* Command change invalidates. */
    rev[1].command[5] = 'z';
    char* h4 = coding_plugin_hook_set_hash(rev, 2);
    assert(h4 && strcmp(h1, h4) != 0);
    free(h4);

    /* Field boundaries cannot collide. */
    coding_plugin_hook_t x[1], y[1];
    memset(x, 0, sizeof(x));
    memset(y, 0, sizeof(y));
    snprintf(x[0].event, sizeof(x[0].event), "E");
    snprintf(x[0].matcher, sizeof(x[0].matcher), "b\x1f" "c");
    snprintf(x[0].command, sizeof(x[0].command), "d");
    snprintf(y[0].event, sizeof(y[0].event), "E");
    snprintf(y[0].matcher, sizeof(y[0].matcher), "b");
    snprintf(y[0].command, sizeof(y[0].command), "c\x1f" "d");
    char* hx = coding_plugin_hook_set_hash(x, 1);
    char* hy = coding_plugin_hook_set_hash(y, 1);
    assert(hx && hy && strcmp(hx, hy) != 0);
    free(hx);
    free(hy);

    char* empty = coding_plugin_hook_set_hash(NULL, 0);
    assert(empty != NULL);
    assert(strcmp(empty, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
    free(empty);
    free(h1);
    printf("[PASS] plugin hook set hash\n");
}

static void
test_trust_map(void)
{
    char tmpl[] = "/tmp/pico-plugtrust-XXXXXX";
    char* home = mkdtemp(tmpl);
    assert(home != NULL);

    char* path = coding_plugin_hook_trust_path(home);
    assert(path && strstr(path, "/plugins/hook_trust.json") != NULL);
    free(path);

    coding_plugin_hook_trust_map_t map;
    memset(&map, 0, sizeof(map));
    assert(coding_plugin_hook_trust_load(home, &map));
    assert(map.count == 0);

    const char* h_a = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    assert(coding_plugin_hook_trust_set(home, "sample@local", h_a));
    memset(&map, 0, sizeof(map));
    assert(coding_plugin_hook_trust_load(home, &map));
    assert(map.count == 1);
    assert(coding_plugin_hook_trust_is_trusted(&map, "sample@local", h_a));
    assert(!coding_plugin_hook_trust_is_trusted(&map, "sample@local", "bbbb"));
    assert(!coding_plugin_hook_trust_is_trusted(&map, "other@local", h_a));
    coding_plugin_hook_trust_free(&map);

    path = coding_plugin_hook_trust_path(home);
    struct stat st;
    assert(stat(path, &st) == 0);
    assert((st.st_mode & 0777) == 0600);
    char* raw = read_file(path);
    assert(raw && strstr(raw, "sample@local") != NULL);
    free(raw);

    assert(coding_plugin_hook_trust_remove(home, "sample@local"));
    memset(&map, 0, sizeof(map));
    assert(coding_plugin_hook_trust_load(home, &map));
    assert(map.count == 0);
    coding_plugin_hook_trust_free(&map);

    write_file(path, "{not valid json");
    memset(&map, 0, sizeof(map));
    assert(coding_plugin_hook_trust_load(home, &map));
    assert(map.count == 0);
    coding_plugin_hook_trust_free(&map);
    free(path);
    printf("[PASS] trust map persistence\n");
}

static void
test_scan_migration_and_merge(void)
{
    char tmpl[] = "/tmp/pico-plughook-XXXXXX";
    char* home = mkdtemp(tmpl);
    assert(home != NULL);
    char pdir[512], manifest[600], hookfile[600], marker[600];
    /* Baseline migration marker: a fresh user shouldn't auto-trust future installs. */
    coding_plugin_hook_trust_ensure_migrated(home);
    snprintf(marker, sizeof(marker), "%s/plugins/.hook_trust_migrated", home);
    assert(access(marker, F_OK) == 0);

    plug_dir(home, "demo", pdir, sizeof(pdir));
    snprintf(manifest, sizeof(manifest), "%s/plugin.json", pdir);
    write_file(manifest,
               "{\"id\":\"demo\",\"name\":\"Demo\",\"hooks\":{"
               "\"PreToolUse\":[{\"matcher\":\"shell_exec\",\"hooks\":["
               "{\"type\":\"command\",\"command\":\"echo inline $CLAUDE_PLUGIN_ROOT\",\"timeout\":7}]}]}}");
    mkdir_p(pdir);
    char hdir[600];
    snprintf(hdir, sizeof(hdir), "%s/hooks", pdir);
    mkdir_p(hdir);
    snprintf(hookfile, sizeof(hookfile), "%s/hooks.json", pdir);
    write_file(hookfile,
               "{\"hooks\":{"
               "\"PreToolUse\":[{\"matcher\":\"shell_exec\",\"hooks\":["
               "{\"type\":\"command\",\"command\":\"echo inline $CLAUDE_PLUGIN_ROOT\"}]}],"
               "\"Stop\":[{\"hooks\":[{\"type\":\"command\",\"command\":\"echo done\"},"
               "{\"type\":\"prompt\",\"command\":\"ignored\"}]}]}}");

    coding_plugin_hook_status_t* sts = NULL;
    size_t n = 0;
    assert(coding_plugin_hook_discover(home, &sts, &n));
    assert(n == 1);
    assert(strcmp(sts[0].plugin, "demo") == 0);
    assert(strcmp(sts[0].plugin_id, "demo@local") == 0);
    assert(sts[0].hook_count == 2);
    assert(strcmp(sts[0].events, "pre_tool_use,stop") == 0);
    assert(strlen(sts[0].hash) == 64);
    assert(!sts[0].trusted);
    char first_hash[65];
    snprintf(first_hash, sizeof(first_hash), "%s", sts[0].hash);
    coding_plugin_hook_status_list_free(sts, n);

    /* Untrusted plugin hooks are withheld from the active runtime set. */
    ai_coding_hooks_t hk;
    memset(&hk, 0, sizeof(hk));
    assert(coding_plugin_hooks_merge_trusted(home, &hk) == 0);
    assert(hk.pre_tool_use_count == 0 && hk.stop_count == 0);

    char err[256] = {0};
    coding_plugin_hook_status_t one;
    memset(&one, 0, sizeof(one));
    assert(coding_plugin_hook_trust_plugin(home, "demo", true, &one, err, sizeof(err)) == 0);
    assert(one.trusted && one.hook_count == 2);
    assert(strcmp(one.hash, first_hash) == 0);
    assert(coding_plugin_hooks_merge_trusted(home, &hk) == 1);
    assert(hk.pre_tool_use_count == 1);
    assert(strcmp(hk.pre_tool_use[0], "echo done") != 0); /* stop command */
    assert(strstr(hk.pre_tool_use[0], "$CLAUDE_PLUGIN_ROOT") == NULL);
    assert(strstr(hk.pre_tool_use[0], pdir) != NULL);
    assert(strcmp(hk.pre_tool_matchers[0], "shell_exec") == 0);
    assert(hk.stop_count == 1 && strcmp(hk.stop[0], "echo done") == 0);

    /* Command expansion with plugin root, dedup and non-command ignored. */
    coding_plugin_hook_list_t list;
    memset(&list, 0, sizeof(list));
    assert(coding_plugin_hook_scan_plugin(pdir, "demo@local", &list, err, sizeof(err)));
    assert(list.count == 2);
    assert(strstr(list.items[0].command, "$CLAUDE_PLUGIN_ROOT") == NULL);
    assert(strstr(list.items[0].command, pdir) != NULL);
    coding_plugin_hook_list_free(&list);

    /* Manifest custom hooks path is authoritative when present. */
    char tmpl_c[] = "/tmp/pico-plughook-cpath-XXXXXX";
    char* home_c = mkdtemp(tmpl_c);
    assert(home_c != NULL);
    char pdir2[512], manifest2[600], custom[600];
    plug_dir(home_c, "cpath", pdir2, sizeof(pdir2));
    mkdir_p(pdir2);
    snprintf(manifest2, sizeof(manifest2), "%s/plugin.json", pdir2);
    write_file(manifest2,
               "{\"id\":\"cpath\",\"name\":\"CPath\",\"hooks\":\"hooks/custom.json\"}");
    snprintf(custom, sizeof(custom), "%s/hooks/custom.json", pdir2);
    mkdir_p(pdir2);
    char hdir2[600];
    snprintf(hdir2, sizeof(hdir2), "%s/hooks", pdir2);
    mkdir_p(hdir2);
    write_file(custom,
               "{\"PostToolUse\":[{\"matcher\":\"apply_patch\",\"hooks\":["
               "{\"type\":\"command\",\"command\":\"echo custom\"}]}]}");
    coding_plugin_hook_list_t list2;
    memset(&list2, 0, sizeof(list2));
    assert(coding_plugin_hook_scan_plugin(pdir2, "cpath@local", &list2, err, sizeof(err)));
    assert(list2.count == 1);
    assert(strcmp(list2.items[0].event, "post_tool_use") == 0);
    assert(strcmp(list2.items[0].matcher, "apply_patch") == 0);
    assert(strcmp(list2.items[0].command, "echo custom") == 0);
    coding_plugin_hook_list_free(&list2);

    /* Modifying trusted hooks invalidates trust until re-trusted. */
    write_file(manifest,
               "{\"id\":\"demo\",\"name\":\"Demo\",\"hooks\":{"
               "\"PreToolUse\":[{\"matcher\":\"shell_exec\",\"hooks\":["
               "{\"type\":\"command\",\"command\":\"echo CHANGED\"}]}]}}");
    snprintf(hookfile, sizeof(hookfile), "%s/hooks.json", pdir);
    (void)unlink(hookfile);
    sts = NULL;
    n = 0;
    assert(coding_plugin_hook_discover(home, &sts, &n));
    assert(n == 1 && !sts[0].trusted);
    coding_plugin_hook_status_list_free(sts, n);

    /* Migration first run trusts existing installs and is idempotent. */
    char tmpl2[] = "/tmp/pico-plugmig-XXXXXX";
    char* home2 = mkdtemp(tmpl2);
    assert(home2 != NULL);
    char pdir3[512], manifest3[600];
    plug_dir(home2, "legacy", pdir3, sizeof(pdir3));
    snprintf(manifest3, sizeof(manifest3), "%s/plugin.json", pdir3);
    write_file(manifest3,
               "{\"id\":\"legacy\",\"name\":\"Legacy\",\"hooks\":{"
               "\"Stop\":[{\"hooks\":[{\"type\":\"command\",\"command\":\"echo m1\"}]}]}}");
    coding_plugin_hook_trust_ensure_migrated(home2);
    coding_plugin_hook_trust_map_t map;
    memset(&map, 0, sizeof(map));
    assert(coding_plugin_hook_trust_load(home2, &map));
    assert(map.count == 1 && strcmp(map.ids[0], "legacy@local") == 0);
    coding_plugin_hook_trust_free(&map);
    write_file(manifest3,
               "{\"id\":\"legacy\",\"name\":\"Legacy\",\"hooks\":{"
               "\"Stop\":[{\"hooks\":[{\"type\":\"command\",\"command\":\"echo m2\"}]}]}}");
    coding_plugin_hook_trust_ensure_migrated(home2);
    memset(&map, 0, sizeof(map));
    assert(coding_plugin_hook_trust_load(home2, &map));
    assert(map.count == 1);
    coding_plugin_hook_status_t* st2 = NULL;
    size_t n2 = 0;
    assert(coding_plugin_hook_discover(home2, &st2, &n2));
    assert(n2 == 1 && !st2[0].trusted);
    coding_plugin_hook_status_list_free(st2, n2);
    coding_plugin_hook_trust_free(&map);

    /* Trust resolution errors. */
    memset(&one, 0, sizeof(one));
    err[0] = '\0';
    assert(coding_plugin_hook_trust_plugin(home2, "missing", true, &one, err, sizeof(err)) != 0);
    assert(strstr(err, "has no hooks") != NULL);
    /* Retrust legacy after command change so resolve sees its new hook. */
    coding_plugin_hook_status_t trusted2;
    memset(&trusted2, 0, sizeof(trusted2));
    assert(coding_plugin_hook_trust_plugin(home2, "legacy", true, &trusted2, err, sizeof(err)) == 0);
    coding_plugin_hook_status_free(&trusted2);

    /* Hooks resolve merges base + trusted, cap 8, unknown plugin dirs ignored. */
    ai_coding_hooks_t base;
    memset(&base, 0, sizeof(base));
    snprintf(base.stop[0], sizeof(base.stop[0]), "echo base");
    base.stop_count = 1;
    ai_coding_hooks_t merged;
    memset(&merged, 0, sizeof(merged));
    assert(coding_plugin_hooks_resolve(home2, &base, &merged));
    assert(merged.stop_count == 2);
    assert(strcmp(merged.stop[0], "echo base") == 0);
    assert(strcmp(merged.stop[1], "echo m2") == 0);
    printf("[PASS] scan/migration/merge\n");
}

static void
test_hooks_set_with_plugins(void)
{
    char tmpl[] = "/tmp/pico-plughset-XXXXXX";
    char* home = mkdtemp(tmpl);
    assert(home != NULL);
    char pdir[512], manifest[600];
    plug_dir(home, "live", pdir, sizeof(pdir));
    snprintf(manifest, sizeof(manifest), "%s/plugin.json", pdir);
    write_file(manifest,
               "{\"id\":\"live\",\"name\":\"Live\",\"hooks\":{"
               "\"Stop\":[{\"hooks\":[{\"type\":\"command\",\"command\":\"echo live\"}]}]}}");
    coding_plugin_hook_trust_ensure_migrated(home);
    /* Migration trusted the existing plugin. */
    char old_home[512] = {0};
    const char* prev = getenv("PICO_AGENT_HOME");
    if (prev) {
        snprintf(old_home, sizeof(old_home), "%s", prev);
    }
    setenv("PICO_AGENT_HOME", home, 1);
    ai_coding_hooks_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.stop[0], sizeof(cfg.stop[0]), "echo config");
    cfg.stop_count = 1;
    coding_hooks_set_with_plugins(&cfg);
    ai_coding_hooks_t got;
    coding_hooks_get(&got);
    assert(got.stop_count == 2 && strcmp(got.stop[1], "echo live") == 0);
    coding_hooks_clear();
    if (prev) {
        setenv("PICO_AGENT_HOME", old_home, 1);
    } else {
        unsetenv("PICO_AGENT_HOME");
    }
    printf("[PASS] coding_hooks_set_with_plugins\n");
}

int
main(void)
{
    test_hook_set_hash();
    test_trust_map();
    test_scan_migration_and_merge();
    test_hooks_set_with_plugins();
    printf("ALL plugin hook trust unit tests PASSED\n");
    return 0;
}
