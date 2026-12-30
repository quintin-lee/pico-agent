/* Unit tests for automation catalogs: v2 load/save, migration, recovery, shutdown. */
#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/host/thread_host_automations_internal.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>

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
init_host(thread_host_t* h, const char* home)
{
    memset(h, 0, sizeof(*h));
    pthread_mutex_init(&h->lock, NULL);
    pthread_mutex_init(&h->stdout_lock, NULL);
    pthread_cond_init(&h->idle_cond, NULL);
    pthread_cond_init(&h->sched_cond, NULL);
    snprintf(h->pico_home, sizeof(h->pico_home), "%s", home);
    snprintf(h->desktop_dir, sizeof(h->desktop_dir), "%s/desktop", home);
    snprintf(h->sessions_dir, sizeof(h->sessions_dir), "%s/sessions", home);
    h->opts.default_sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    h->opts.default_approval = AI_APPROVAL_ON_REQUEST;
    h->opts.has_sandbox = true;
    h->opts.has_approval = true;
}

static void
destroy_host(thread_host_t* h)
{
    th_automation_catalog_free(h);
    th_catalog_free(h);
    pthread_cond_destroy(&h->sched_cond);
    pthread_cond_destroy(&h->idle_cond);
    pthread_mutex_destroy(&h->stdout_lock);
    pthread_mutex_destroy(&h->lock);
}

static void
write_catalog(const char* home, const char* filename, const char* body)
{
    char dir[PATH_MAX], path[PATH_MAX + 256];
    snprintf(dir, sizeof(dir), "%s/desktop", home);
    mkdir(dir, 0700);
    snprintf(path, sizeof(path), "%s/%.255s", dir, filename);
    write_text(path, body);
}

static int64_t
now_ms(void)
{
    return th_automation_now_ms();
}

int
main(void)
{
    char tmpl[] = "/tmp/pico-auto-unit-XXXXXX";
    char* root = mkdtemp(tmpl);
    assert(root != NULL);

    char home[PATH_MAX];
    snprintf(home, sizeof(home), "%s/home", root);
    assert(mkdir(home, 0700) == 0);

    int64_t now = now_ms();

    /* 1. Fresh home: catalogs initialize empty. */
    thread_host_t h;
    init_host(&h, home);
    assert(th_automation_catalog_load(&h) == 0);
    assert(h.automation_count == 0 && h.run_count == 0);
    assert(h.review_count == 0 && h.template_count == 0);
    assert(h.automations_loaded);
    assert(h.heartbeat_interval_ms == 30000);
    destroy_host(&h);

    /* 2. v2 round trip: automations, runs, reviews, templates. */
    char body[4096];
    snprintf(body, sizeof(body),
        "{\"version\":2,\"automations\":[{"
        "\"id\":\"auto_1\",\"name\":\"Nightly\",\"projectPath\":\"/tmp/proj\","
        "\"schedule\":{\"kind\":\"cron\",\"expr\":\"0 2 * * *\",\"tz\":\"system\"},"
        "\"prompt\":\"do it\",\"skills\":[\"s1\",\"s2\"],"
        "\"worktree\":{\"mode\":\"dedicated\",\"name\":\"wt-nightly\",\"autoCleanup\":false},"
        "\"model\":\"m1\",\"enabled\":true,\"nextRunMs\":%lld}]}",
        (long long)(now + 3600000));
    write_catalog(home, "automations.json", body);
    snprintf(body, sizeof(body),
        "{\"version\":2,\"runs\":["
        "{\"id\":\"run_1\",\"automationId\":\"auto_1\",\"startedMs\":%lld,"
        "\"status\":\"running\",\"threadId\":\"th_1\",\"worktreeName\":\"wt-nightly\","
        "\"summary\":\"\",\"error\":\"\"},"
        "{\"id\":\"run_2\",\"automationId\":\"auto_1\",\"startedMs\":%lld,"
        "\"status\":\"pending\",\"threadId\":\"\",\"summary\":\"\",\"error\":\"\"},"
        "{\"id\":\"run_3\",\"automationId\":\"auto_1\",\"startedMs\":%lld,"
        "\"status\":\"pending\",\"threadId\":\"\",\"summary\":\"\",\"error\":\"\"}]}",
        (long long)(now - 60000), (long long)(now - 60000), (long long)(now - 1000));
    write_catalog(home, "automation_runs.json", body);
    write_catalog(home, "review_queue.json",
        "{\"version\":2,\"items\":[{\"id\":\"review_1\",\"automationId\":\"auto_1\","
        "\"runId\":\"run_1\",\"threadId\":\"th_1\",\"title\":\"Review: Nightly\","
        "\"content\":\"proposal\",\"createdMs\":1,\"status\":\"pending\",\"resolvedMs\":0}]}");
    write_catalog(home, "thread_templates.json",
        "{\"version\":2,\"templates\":[{\"id\":\"tpl_1\",\"name\":\"Tpl\","
        "\"projectPath\":\"/tmp/proj\",\"systemPrompt\":\"sys\",\"firstPrompt\":\"go\","
        "\"worktree\":{\"mode\":\"project\"},\"model\":\"\",\"createdAtMs\":1}]}");

    init_host(&h, home);
    assert(th_automation_catalog_load(&h) == 0);
    assert(h.automation_count == 1);
    th_automation_t* a = &h.automations[0];
    assert(strcmp(a->id, "auto_1") == 0);
    assert(strcmp(a->name, "Nightly") == 0);
    assert(strcmp(a->project_path, "/tmp/proj") == 0);
    assert(strcmp(a->schedule_kind, "cron") == 0);
    assert(strcmp(a->schedule_expr, "0 2 * * *") == 0);
    assert(strcmp(a->schedule_tz, "system") == 0);
    assert(strcmp(a->prompt, "do it") == 0);
    assert(strcmp(a->skills, "s1,s2") == 0);
    assert(strcmp(a->worktree_mode, "dedicated") == 0);
    assert(strcmp(a->worktree_name, "wt-nightly") == 0);
    assert(a->worktree_auto_cleanup == false);
    assert(strcmp(a->model, "m1") == 0);
    assert(a->enabled == true);
    assert(a->next_run_ms == now + 3600000);

    assert(h.run_count == 3);
    /* running -> skipped, old pending -> skipped, fresh pending stays pending */
    assert(strcmp(h.runs[0].status, "skipped") == 0);
    assert(strcmp(h.runs[0].error, "host restarted") == 0);
    assert(h.runs[0].finished_ms != 0);
    assert(strcmp(h.runs[1].status, "skipped") == 0);
    assert(strcmp(h.runs[2].status, "pending") == 0);
    assert(strcmp(h.runs[0].thread_id, "th_1") == 0);

    assert(h.review_count == 1);
    assert(strcmp(h.reviews[0].id, "review_1") == 0);
    assert(strcmp(h.reviews[0].status, "pending") == 0);
    assert(strcmp(h.reviews[0].content, "proposal") == 0);

    assert(h.template_count == 1);
    assert(strcmp(h.templates[0].id, "tpl_1") == 0);
    assert(strcmp(h.templates[0].system_prompt, "sys") == 0);
    assert(strcmp(h.templates[0].first_prompt, "go") == 0);
    assert(strcmp(h.templates[0].worktree_mode, "project") == 0);

    /* 3. Shutdown cancels pending/running runs and persists. */
    pthread_mutex_lock(&h.lock);
    th_run_t r = {0};
    snprintf(r.id, sizeof(r.id), "run_4");
    snprintf(r.automation_id, sizeof(r.automation_id), "auto_1");
    r.started_ms = now;
    snprintf(r.status, sizeof(r.status), "running");
    h.runs[h.run_count++] = r;
    pthread_mutex_unlock(&h.lock);
    th_automation_catalog_shutdown(&h);
    for (size_t i = 0; i < h.run_count; i++) {
        assert(strcmp(h.runs[i].status, "running") != 0);
        assert(strcmp(h.runs[i].status, "pending") != 0);
    }
    assert(strcmp(h.runs[3].status, "cancelled") == 0);
    /* Persisted: reload sees cancelled not skipped */
    destroy_host(&h);
    init_host(&h, home);
    assert(th_automation_catalog_load(&h) == 0);
    assert(strcmp(h.runs[3].status, "cancelled") == 0);
    destroy_host(&h);

    /* 4. Legacy v1 treated as empty (no warnings, no backup). */
    write_catalog(home, "automations.json", "{\"version\":1,\"automations\":[{\"id\":\"old\"}]}");
    init_host(&h, home);
    assert(th_automation_catalog_load(&h) == 0);
    assert(h.automation_count == 0);
    destroy_host(&h);

    /* 5. Unknown version -> warning + corrupt backup + empty. */
    char desk[PATH_MAX + 32], auto_path[PATH_MAX + 64];
    snprintf(desk, sizeof(desk), "%s/desktop", home);
    snprintf(auto_path, sizeof(auto_path), "%s/automations.json", desk);
    write_catalog(home, "automations.json", "{\"version\":99,\"automations\":[{\"id\":\"x\"}]}");
    init_host(&h, home);
    assert(th_automation_catalog_load(&h) == 0);
    assert(h.automation_count == 0);
    assert(h.warning_count == 1);
    assert(strstr(h.warnings[0], "automations") != NULL);
    destroy_host(&h);
    /* Original file moved to .corrupt-<ts> */
    assert(access(auto_path, F_OK) != 0);
    char cmd[PATH_MAX + 128];
    snprintf(cmd, sizeof(cmd), "ls %s/automations.json.corrupt-* >/dev/null 2>&1", desk);
    assert(system(cmd) == 0);

    /* 6. Corrupt JSON -> warning, no crash. */
    write_catalog(home, "review_queue.json", "{not json");
    init_host(&h, home);
    assert(th_automation_catalog_load(&h) == 0);
    assert(h.review_count == 0);
    assert(h.warning_count == 1);
    destroy_host(&h);

    /* 7. Review enqueue: creates a pending item tied to the run and persists. */
    write_catalog(home, "review_queue.json", "{\"version\":2,\"items\":[]}");
    init_host(&h, home);
    assert(th_automation_catalog_load(&h) == 0);
    th_automation_t a_enq;
    memset(&a_enq, 0, sizeof(a_enq));
    snprintf(a_enq.id, sizeof(a_enq.id), "auto_9");
    snprintf(a_enq.name, sizeof(a_enq.name), "Nightly");
    th_run_t r_enq;
    memset(&r_enq, 0, sizeof(r_enq));
    snprintf(r_enq.id, sizeof(r_enq.id), "run_9");
    snprintf(r_enq.thread_id, sizeof(r_enq.thread_id), "th_9");
    int saved_fd = dup(STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    assert(saved_fd >= 0 && devnull >= 0);
    dup2(devnull, STDOUT_FILENO);
    th_auto_enqueue_review(&h, &a_enq, &r_enq, "proposed change");
    fflush(stdout);
    dup2(saved_fd, STDOUT_FILENO);
    close(saved_fd);
    close(devnull);
    assert(h.review_count == 1);
    assert(strncmp(h.reviews[0].id, "review_", 7) == 0);
    assert(strcmp(h.reviews[0].automation_id, "auto_9") == 0);
    assert(strcmp(h.reviews[0].run_id, "run_9") == 0);
    assert(strcmp(h.reviews[0].thread_id, "th_9") == 0);
    assert(strcmp(h.reviews[0].status, "pending") == 0);
    assert(strcmp(h.reviews[0].content, "proposed change") == 0);
    assert(strcmp(h.reviews[0].title, "Review: Nightly") == 0);
    destroy_host(&h);
    /* Persisted to review_queue.json. */
    init_host(&h, home);
    assert(th_automation_catalog_load(&h) == 0);
    assert(h.review_count == 1);
    assert(strcmp(h.reviews[0].automation_id, "auto_9") == 0);
    destroy_host(&h);

    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    (void)system(cmd);
    printf("PASS test_automation_catalog\n");
    return 0;
}
