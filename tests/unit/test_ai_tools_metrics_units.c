/**
 * @file test_ai_tools_metrics_units.c
 * @brief Direct unit tests for the tool metrics ring buffer, exec capture and JSONL sidecar.
 */
#include "services/ai/tools/tool_metrics.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const ai_tool_metric_t*
last_metric(size_t* count)
{
    const ai_tool_metric_t* recent = ai_tool_metrics_get_recent(count);
    assert(recent != NULL && *count > 0);
    return &recent[*count - 1];
}

static void
test_ring_and_sidecar(const char* dir)
{
    assert(setenv("PICO_AGENT_HOME", dir, 1) == 0);
    ai_tool_metrics_reset(true);
    size_t count = 99;
    ai_tool_metrics_get_recent(&count);
    assert(count == 0);

    ai_tool_metric_record(NULL);
    ai_tool_metric_t m = {0};
    m.ts_ms = 1000;
    m.duration_ms = 12;
    m.user_id = 1;
    m.session_id = 2;
    strcpy(m.tool, "read_file");
    m.result_bytes = 34;
    ai_tool_metric_record(&m);

    ai_tool_metric_t auto_ts = {0};
    auto_ts.duration_ms = 3;
    ai_tool_metric_record(&auto_ts);

    const ai_tool_metric_t* recent = ai_tool_metrics_get_recent(&count);
    assert(recent != NULL && count == 2);
    assert(recent[0].ts_ms == 1000);
    assert(recent[0].duration_ms == 12);
    assert(recent[0].user_id == 1 && recent[0].session_id == 2);
    assert(strcmp(recent[0].tool, "read_file") == 0);
    assert(recent[0].result_bytes == 34);
    assert(recent[1].ts_ms > 0);
    assert(strcmp(recent[1].tool, "unknown") == 0);

    char path[512];
    snprintf(path, sizeof(path), "%s/toolmetrics.jsonl", dir);
    FILE* f = fopen(path, "r");
    assert(f != NULL);
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    assert(strstr(buf, "\"v\":1") != NULL);
    assert(strstr(buf, "read_file") != NULL);
    assert(strstr(buf, "unknown") != NULL);
    printf("[PASS] metrics ring recording, auto timestamp/tool and JSONL sidecar\n");
}

static void
test_record_exec(void)
{
    ai_tool_metrics_reset(true);
    struct timespec start;
    assert(!ai_tool_metric_capture_start(NULL));
    assert(ai_tool_metric_capture_start(&start));

    const char* result = "{\"data\":\"ok\",\"truncated\" : true}";
    ai_tool_metric_record_exec(5, 6, "read_file", result, &start);
    size_t count = 0;
    const ai_tool_metric_t* m = last_metric(&count);
    assert(m->user_id == 5 && m->session_id == 6);
    assert(strcmp(m->tool, "read_file") == 0);
    assert(m->result_bytes == strlen(result));
    assert(!m->is_error);
    assert(m->truncated);
    assert(m->duration_ms >= 0);
    assert(m->ts_ms > 0);

    ai_tool_metric_record_exec(7, 8, NULL, NULL, &start);
    m = last_metric(&count);
    assert(strcmp(m->tool, "unknown") == 0);
    assert(m->result_bytes == 0);
    assert(m->is_error);
    assert(!m->truncated);

    ai_tool_metric_record_exec(1, 2, "t", "{\"error\":\"boom\"}", &start);
    m = last_metric(&count);
    assert(m->is_error && !m->truncated);

    ai_tool_metric_record_exec(1, 2, "t", "{\"error\":false}", &start);
    m = last_metric(&count);
    assert(!m->is_error);

    ai_tool_metric_record_exec(1, 2, "t", "{\"error\":null}", &start);
    m = last_metric(&count);
    assert(!m->is_error);

    ai_tool_metric_record_exec(1, 2, "t", "{}", &start);
    m = last_metric(&count);
    assert(!m->is_error && !m->truncated);

    ai_tool_metric_record_exec(1, 2, "t", "{\"truncated\":false}", &start);
    m = last_metric(&count);
    assert(!m->is_error && !m->truncated);

    ai_tool_metric_record_exec(1, 2, "t", "plain text", &start);
    m = last_metric(&count);
    assert(!m->is_error && !m->truncated);

    ai_tool_metric_record_exec(1, 2, "t", "", &start);
    m = last_metric(&count);
    assert(m->is_error && m->result_bytes == 0);
    printf("[PASS] exec duration/error/truncated heuristics\n");
}

static void
test_ring_capacity(void)
{
    ai_tool_metrics_reset(false);
    for (int i = 1; i <= 257; i++) {
        ai_tool_metric_t m = {0};
        m.ts_ms = i;
        strcpy(m.tool, "t");
        ai_tool_metric_record(&m);
    }
    size_t count = 0;
    const ai_tool_metric_t* recent = ai_tool_metrics_get_recent(&count);
    assert(recent != NULL && count == 256);
    assert(recent[0].ts_ms == 257);
    assert(recent[1].ts_ms == 2);
    assert(recent[255].ts_ms == 256);
    ai_tool_metrics_get_recent(NULL);
    printf("[PASS] 256-entry ring overwrite ordering\n");
}

int
main(void)
{
    char dir[] = "/tmp/pico-test-toolmetrics-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    assert(setenv("PICO_AGENT_HOME", dir, 1) == 0);
    test_ring_and_sidecar(dir);
    test_record_exec();
    test_ring_capacity();
    ai_tool_metrics_reset(true);
    assert(rmdir(dir) == 0);
    unsetenv("PICO_AGENT_HOME");
    printf("ALL ai-tools-metrics tests PASSED\n");
    return 0;
}
