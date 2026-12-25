#include "cli/app_server/app_server_thread_ext_priv.h"
#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/host/thread_host_repo_priv.h"
#include "cli/app_server/host/thread_host_ext_priv.h"
#include "cli/session/coding_session.h"
#include "cli/session/coding_session_priv.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void
write_text(const char* path, const char* text)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    size_t len = strlen(text);
    assert(fwrite(text, 1, len, fp) == len);
    assert(fclose(fp) == 0);
}

static void
init_test_host(thread_host_t* h, const char* home, const char* sessions)
{
    memset(h, 0, sizeof(*h));
    pthread_mutex_init(&h->lock, NULL);
    pthread_mutex_init(&h->stdout_lock, NULL);
    pthread_cond_init(&h->idle_cond, NULL);
    snprintf(h->pico_home, sizeof(h->pico_home), "%s", home);
    snprintf(h->desktop_dir, sizeof(h->desktop_dir), "%s/desktop", home);
    snprintf(h->sessions_dir, sizeof(h->sessions_dir), "%s", sessions);
    h->opts.default_sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    h->opts.default_approval = AI_APPROVAL_ON_REQUEST;
    h->opts.has_sandbox = true;
    h->opts.has_approval = true;
}

static void
destroy_test_host(thread_host_t* h)
{
    th_catalog_free(h);
    pthread_cond_destroy(&h->idle_cond);
    pthread_mutex_destroy(&h->stdout_lock);
    pthread_mutex_destroy(&h->lock);
}

int
main(void)
{
    char tmpl[] = "/tmp/pico-th-unit-XXXXXX";
    char* root = mkdtemp(tmpl);
    assert(root != NULL);

    char home[PATH_MAX], proj[PATH_MAX], proj_link[PATH_MAX], outside_sess[PATH_MAX];
    snprintf(home, sizeof(home), "%s/home", root);
    snprintf(proj, sizeof(proj), "%s/real-proj", root);
    snprintf(proj_link, sizeof(proj_link), "%s/link-proj", root);
    snprintf(outside_sess, sizeof(outside_sess), "%s/outside.json", root);
    assert(mkdir(home, 0700) == 0);
    assert(mkdir(proj, 0700) == 0);
    assert(symlink(proj, proj_link) == 0);
    write_text(outside_sess, "{\"id\":\"evil\",\"workspace_root\":\"/\"}");

    /* 1. PICO_AGENT_HOME-only session path unification & *.ext.json skip */
    setenv("PICO_AGENT_HOME", home, 1);
    unsetenv("PICO_AGENT_SESSION_DIR");
    unsetenv("CODEX_REQUIREMENTS_FILE");
    unsetenv("PICO_AGENT_REQUIREMENTS_FILE");

    char dir1[PATH_MAX], dir2[PATH_MAX];
    assert(pico_cli_session_get_dir(dir1, sizeof(dir1)));
    assert(app_server_thread_ext_priv_sessions_dir_path(dir2, sizeof(dir2)));
    assert(strcmp(dir1, dir2) == 0);
    char expect_sess[PATH_MAX];
    snprintf(expect_sess, sizeof(expect_sess), "%s/sessions", home);
    assert(strcmp(dir1, expect_sess) == 0);

    pico_cli_session_meta_t m;
    memset(&m, 0, sizeof(m));
    snprintf(m.id, sizeof(m.id), "20261225-000001-aaaa");
    snprintf(m.title, sizeof(m.title), "First");
    snprintf(m.workspace_root, sizeof(m.workspace_root), "%s", proj_link);
    m.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    m.approval = AI_APPROVAL_ON_REQUEST;
    m.updated_at = 1700000001;
    m.created_at = 1700000001;
    csilk_json_t* hist = csilk_json_array();
    csilk_json_t* umsg = csilk_json_object();
    csilk_json_add_string(umsg, "role", "user");
    csilk_json_add_string(umsg, "content", "hello world preview");
    csilk_json_array_append(hist, umsg);
    assert(pico_cli_session_save(&m, hist) == 0);
    csilk_json_free(hist);

    char ext_path[PATH_MAX];
    assert(app_server_thread_ext_priv_ext_path(m.id, ext_path, sizeof(ext_path)));
    write_text(ext_path, "{\"sectionId\":\"sec_1\"}");

    /* *.ext.json must be ignored by session list and prefix resolution */
    pico_cli_session_meta_t items[8];
    int cnt = pico_cli_session_list(NULL, items, 8);
    assert(cnt == 1);
    assert(strcmp(items[0].id, m.id) == 0);
    char resolved_path[PATH_MAX];
    assert(pico_cs_resolve_session_file("20261225-000001", resolved_path, sizeof(resolved_path)) == 0);
    assert(strstr(resolved_path, ".ext.json") == NULL);

    /* 2. Bootstrap symlink escape rejection vs valid external project symlink */
    char esc_link[PATH_MAX];
    snprintf(esc_link, sizeof(esc_link), "%s/sessions/escape.json", home);
    assert(symlink(outside_sess, esc_link) == 0);

    thread_host_t h;
    init_test_host(&h, home, expect_sess);
    assert(th_catalog_load(&h) == 0);
    assert(h.project_count == 1);
    assert(strcmp(h.projects[0].path, proj) == 0); /* canonicalized */
    bool saw_escape_warn = false;
    for (size_t i = 0; i < h.warning_count; i++) {
        if (strstr(h.warnings[i], "escape.json") != NULL) saw_escape_warn = true;
    }
    assert(saw_escape_warn);

    struct stat dst;
    assert(stat(h.desktop_dir, &dst) == 0 && (dst.st_mode & 0777) == 0700);
    char pfile[PATH_MAX + 32];
    snprintf(pfile, sizeof(pfile), "%s/projects.json", h.desktop_dir);
    assert(stat(pfile, &dst) == 0 && (dst.st_mode & 0777) == 0600);

    /* 3. Session index cache reuse & invalidation */
    assert(h.cache_count == 1);
    assert(strcmp(h.cache[0].ext_section_id, "sec_1") == 0);
    assert(strstr(h.cache[0].preview, "hello world preview") != NULL);
    th_refresh_session_cache_locked(&h, false);
    assert(h.cache_count == 1);
    th_invalidate_session_cache_locked(&h, m.id);
    th_refresh_session_cache_locked(&h, false);
    assert(h.cache_count == 1);

    /* 4. Per-project monotonic policy clamping & requirements.toml */
    char req_path[PATH_MAX];
    snprintf(req_path, sizeof(req_path), "%s/requirements.toml", root);
    write_text(req_path,
               "allowed_approval_policies = [\"untrusted\", \"on-request\"]\n"
               "allowed_sandbox_modes = [\"read-only\"]\n");
    setenv("PICO_AGENT_REQUIREMENTS_FILE", req_path, 1);

    ai_sandbox_mode_t eff_sb = AI_SANDBOX_DANGER_FULL_ACCESS;
    ai_approval_policy_t eff_ap = AI_APPROVAL_NEVER;
    bool clamped = false;
    char wbuf[256] = {0};
    assert(th_resolve_effective_policy(&h, proj,
                                       true, AI_SANDBOX_DANGER_FULL_ACCESS,
                                       true, AI_APPROVAL_NEVER,
                                       &eff_sb, &eff_ap, &clamped,
                                       wbuf, sizeof(wbuf)));
    assert(clamped);
    assert(eff_sb == AI_SANDBOX_READ_ONLY);
    assert(eff_ap == AI_APPROVAL_ON_REQUEST);
    ai_sandbox_mode_t parsed_sb;
    ai_approval_policy_t parsed_ap;
    assert(!th_parse_sandbox_strict("bogus", &parsed_sb));
    assert(!th_parse_approval_strict("bogus", &parsed_ap));
    unsetenv("PICO_AGENT_REQUIREMENTS_FILE");
    destroy_test_host(&h);

    /* 5. Corrupt JSON backup + warning & unknown version failure */
    char efile[PATH_MAX + 32];
    snprintf(efile, sizeof(efile), "%s/desktop/thread_entries.json", home);
    write_text(efile, "{not valid json");
    init_test_host(&h, home, expect_sess);
    assert(th_catalog_load(&h) == 0);
    bool saw_corrupt = false;
    for (size_t i = 0; i < h.warning_count; i++) {
        if (strstr(h.warnings[i], "corrupt") != NULL) saw_corrupt = true;
    }
    assert(saw_corrupt);
    destroy_test_host(&h);

    write_text(pfile, "{\"version\":99,\"projects\":[]}");
    init_test_host(&h, home, expect_sess);
    assert(th_catalog_load(&h) != 0);
    destroy_test_host(&h);

    /* 6. Cross-process flock serialization */
    char lock_path[PATH_MAX + 16];
    snprintf(lock_path, sizeof(lock_path), "%s.lock", resolved_path);
    int pfd[2];
    assert(pipe(pfd) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(pfd[0]);
        int lfd = open(lock_path, O_CREAT | O_RDWR, 0600);
        assert(lfd >= 0);
        assert(flock(lfd, LOCK_EX) == 0);
        char c = 'L';
        assert(write(pfd[1], &c, 1) == 1);
        close(pfd[1]);
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 250000000L};
        nanosleep(&ts, NULL);
        (void)flock(lfd, LOCK_UN);
        close(lfd);
        _exit(0);
    }
    close(pfd[1]);
    char ready = 0;
    assert(read(pfd[0], &ready, 1) == 1);
    close(pfd[0]);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(pico_cli_session_rename(m.id, "Renamed After Lock") == 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    int64_t elapsed_ms = (int64_t)(t1.tv_sec - t0.tv_sec) * 1000LL +
                         (int64_t)(t1.tv_nsec - t0.tv_nsec) / 1000000L;
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    assert(elapsed_ms >= 150);

    pico_cli_session_meta_t loaded;
    assert(pico_cli_session_load(m.id, &loaded, NULL) == 0);
    assert(strcmp(loaded.title, "Renamed After Lock") == 0);

    /* Delete removes .json, .ext.json, .rollout.jsonl, .json.lock */
    assert(pico_cli_session_delete(m.id) == 0);
    assert(access(resolved_path, F_OK) != 0);
    assert(access(ext_path, F_OK) != 0);
    assert(access(lock_path, F_OK) != 0);

    /* 7. Phase 2 repo helpers: path validation, UTF-8 sanitize/cap, argv exec */
    assert(th_is_safe_rel_repo_path("src/main.c"));
    assert(th_is_safe_rel_repo_path("a/b/c.txt"));
    assert(!th_is_safe_rel_repo_path(""));
    assert(!th_is_safe_rel_repo_path("/etc/passwd"));
    assert(!th_is_safe_rel_repo_path("-rf"));
    assert(!th_is_safe_rel_repo_path("../secret"));
    assert(!th_is_safe_rel_repo_path("a/../b"));
    assert(!th_is_safe_rel_repo_path("bad\npath"));

    char* ubuf = strdup("hi\xffok-1234567890");
    bool trunc = false;
    th_sanitize_utf8_cap(&ubuf, 8, &trunc);
    assert(trunc);
    assert(strstr(ubuf, "truncated") != NULL);
    assert(strchr(ubuf, '\xff') == NULL);
    free(ubuf);

    char* cat_argv[] = {"cat", NULL};
    char *cout = NULL, *cerr = NULL;
    int cec = -1;
    assert(th_exec_argv(root, cat_argv, "hello-argv", 10, 5000, 1024,
                        &cout, &cerr, &cec, NULL, NULL, 0) == 0);
    assert(cec == 0 && cout && strcmp(cout, "hello-argv") == 0);
    free(cout); free(cerr);

    /* 8. Phase 3 ext helpers: skill name safety, atomic write, symlink refusal, safe delete */
    assert(th_is_safe_skill_name("code-review"));
    assert(th_is_safe_skill_name("my_skill.v1"));
    assert(!th_is_safe_skill_name(""));
    assert(!th_is_safe_skill_name("../escape"));
    assert(!th_is_safe_skill_name("a/b"));
    assert(!th_is_safe_skill_name("-leading"));
    assert(!th_is_safe_skill_name("bad..name"));
    char long_name[80];
    memset(long_name, 'a', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';
    assert(!th_is_safe_skill_name(long_name));

    char sk_root[PATH_MAX];
    char sk_err[256] = {0};
    snprintf(sk_root, sizeof(sk_root), "%s/unit-skills", root);
    assert(th_skill_write_atomic(sk_root, "demo-skill", "---\nname: demo-skill\n---\n\nbody\n",
                                 "interface:\n  display_name: \"Demo\"\n", sk_err, sizeof(sk_err)) == 0);
    char sk_md[PATH_MAX], sk_dir[PATH_MAX];
    snprintf(sk_md, sizeof(sk_md), "%s/demo-skill/SKILL.md", sk_root);
    assert(access(sk_md, F_OK) == 0);

    /* Symlink overwrite must be rejected */
    char sym_target[PATH_MAX];
    snprintf(sym_target, sizeof(sym_target), "%s/sym-target.md", root);
    write_text(sym_target, "keep");
    snprintf(sk_dir, sizeof(sk_dir), "%s/sym-skill", sk_root);
    assert(mkdir(sk_dir, 0700) == 0);
    char sym_md[PATH_MAX];
    snprintf(sym_md, sizeof(sym_md), "%s/SKILL.md", sk_dir);
    assert(symlink(sym_target, sym_md) == 0);
    assert(th_skill_write_atomic(sk_root, "sym-skill", "evil", NULL, sk_err, sizeof(sk_err)) != 0);
    assert(th_skill_remove_safe(sk_root, "sym-skill", sk_err, sizeof(sk_err)) != 0);

    assert(th_skill_remove_safe(sk_root, "demo-skill", sk_err, sizeof(sk_err)) == 0);
    assert(access(sk_md, F_OK) != 0);
    assert(th_skill_remove_safe(sk_root, "demo-skill", sk_err, sizeof(sk_err)) == -2);

    char cmd[PATH_MAX + 32];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    (void)system(cmd);
    printf("PASS test_thread_host\n");
    return 0;
}
