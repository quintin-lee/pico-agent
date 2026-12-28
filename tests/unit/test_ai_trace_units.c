/**
 * @file test_ai_trace_units.c
 * @brief Direct unit tests for trace spans, trace lifecycle and OTLP payload builders.
 */
#include "common/ai_trace.h"
#include "services/ai/trace/otel.h"
#include "services/ai/trace/span.h"
#include "services/ai/trace/trace.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const csilk_json_t*
find_attr(const csilk_json_t* attrs, const char* key)
{
    if (!attrs) {
        return NULL;
    }
    size_t n = csilk_json_array_size(attrs);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* a = csilk_json_array_get(attrs, i);
        const char*         k = csilk_json_get_string(a, "key");
        if (k && strcmp(k, key) == 0) {
            return csilk_json_get(a, "value");
        }
    }
    return NULL;
}

static void
test_span_lifecycle(void)
{
    ai_span_t span;
    ai_span_start(NULL, "ignored", AI_SPAN_LLM);
    ai_span_finish(NULL, "ok", "ignored");

    ai_span_start(&span, "read_file", AI_SPAN_TOOL);
    assert(strcmp(span.name, "read_file") == 0);
    assert(span.type == AI_SPAN_TOOL);
    assert(strcmp(span.status, "running") == 0);
    assert(span.error == NULL);
    assert(span.tokens == 0);
    span.start_time.tv_sec -= 1;
    ai_span_finish(&span, NULL, NULL);
    assert(span.duration_ms >= 1000);
    assert(strcmp(span.status, "ok") == 0);
    assert(span.error == NULL);

    char long_name[100];
    memset(long_name, 'n', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';
    ai_span_start(&span, long_name, AI_SPAN_WORKFLOW);
    assert(strlen(span.name) == 63);
    ai_span_finish(&span, "failed", "boom");
    assert(strcmp(span.status, "failed") == 0);
    assert(span.error != NULL);
    assert(strcmp(span.error, "boom") == 0);
    free(span.error);
    printf("[PASS] trace span start/finish lifecycle\n");
}

static ai_trace_t*
make_sample_trace(void)
{
    ai_trace_t* t = ai_trace_create(7, 9);
    assert(t != NULL);
    assert(t->user_id == 7);
    assert(t->session_id == 9);
    assert(strcmp(t->status, "ok") == 0);
    assert(strcmp(t->tool_spans, "[]") == 0);
    assert(strcmp(t->input_messages, "[]") == 0);
    assert(strcmp(t->metadata, "{}") == 0);
    assert(t->output_content != NULL && t->output_content[0] == '\0');
    assert(t->start_unix_ns > 0);

    strcpy(t->provider, "openai");
    strcpy(t->model, "gpt-test");
    t->prompt_tokens = 100;
    t->completion_tokens = 20;
    t->cached_tokens = 10;
    t->reasoning_tokens = 5;
    t->cost_usd = 0.123;
    t->latency_ms = 500;
    t->first_token_ms = 42;
    strcpy(t->finish_reason, "stop");
    strcpy(t->status, "error");
    free(t->error_message);
    t->error_message = strdup("upstream boom");
    free(t->input_messages);
    t->input_messages = strdup("hello prompt");
    strcpy(t->output_content, "world answer");
    t->start_unix_ns = 1000000000LL;
    t->end_unix_ns = 1500000000LL;
    ai_trace_add_tool_span(t, "read_file", 12, 34, 1);
    ai_trace_add_tool_span(t, "shell_exec", 5, 0, 0);
    return t;
}

static void
test_otel_traces_payload(void)
{
    ai_trace_t* t = make_sample_trace();
    csilk_json_t* tspans = csilk_json_parse(t->tool_spans);
    assert(tspans && csilk_json_is_array(tspans));
    assert(csilk_json_array_size(tspans) == 2);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(tspans, 0), "name"), "read_file") == 0);
    csilk_json_free(tspans);

    ai_otel_config_t cfg = {0};
    strcpy(cfg.service_name, "svc-test");
    strcpy(cfg.environment, "unit");
    cfg.log_user_prompt = true;
    assert(ai_otel_build_traces_payload_json(NULL, &cfg) == NULL);

    char* payload = ai_otel_build_traces_payload_json(t, &cfg);
    assert(payload != NULL);
    csilk_json_t* root = csilk_json_parse(payload);
    assert(root != NULL);
    const csilk_json_t* rspans = csilk_json_get(root, "resourceSpans");
    assert(csilk_json_array_size(rspans) == 1);
    const csilk_json_t* rs = csilk_json_array_get(rspans, 0);
    const csilk_json_t* res_attrs = csilk_json_get(csilk_json_get(rs, "resource"), "attributes");
    const csilk_json_t* svc = find_attr(res_attrs, "service.name");
    const csilk_json_t* env = find_attr(res_attrs, "deployment.environment");
    assert(svc && strcmp(csilk_json_get_string(svc, "stringValue"), "svc-test") == 0);
    assert(env && strcmp(csilk_json_get_string(env, "stringValue"), "unit") == 0);

    const csilk_json_t* scope_spans = csilk_json_get(rs, "scopeSpans");
    assert(csilk_json_array_size(scope_spans) == 1);
    const csilk_json_t* scope = csilk_json_array_get(scope_spans, 0);
    assert(strcmp(csilk_json_get_string(csilk_json_get(scope, "scope"), "name"), "pico-agent") == 0);
    const csilk_json_t* spans = csilk_json_get(scope, "spans");
    assert(csilk_json_array_size(spans) == 3);

    const csilk_json_t* root_span = csilk_json_array_get(spans, 0);
    assert(strcmp(csilk_json_get_string(root_span, "name"), "pico.agent.turn") == 0);
    assert(csilk_json_get_int(root_span, "kind") == 3);
    assert(strlen(csilk_json_get_string(root_span, "traceId")) == 32);
    const char* root_span_id = csilk_json_get_string(root_span, "spanId");
    assert(root_span_id && strlen(root_span_id) == 16);
    assert(strcmp(csilk_json_get_string(root_span, "startTimeUnixNano"), "1000000000") == 0);
    assert(strcmp(csilk_json_get_string(root_span, "endTimeUnixNano"), "1500000000") == 0);
    const csilk_json_t* attrs = csilk_json_get(root_span, "attributes");
    const csilk_json_t* v = find_attr(attrs, "gen_ai.system");
    assert(v && strcmp(csilk_json_get_string(v, "stringValue"), "openai") == 0);
    v = find_attr(attrs, "gen_ai.request.model");
    assert(v && strcmp(csilk_json_get_string(v, "stringValue"), "gpt-test") == 0);
    v = find_attr(attrs, "gen_ai.usage.input_tokens");
    assert(v && strcmp(csilk_json_get_string(v, "intValue"), "100") == 0);
    v = find_attr(attrs, "gen_ai.usage.output_tokens");
    assert(v && strcmp(csilk_json_get_string(v, "intValue"), "20") == 0);
    v = find_attr(attrs, "gen_ai.usage.cached_input_tokens");
    assert(v && strcmp(csilk_json_get_string(v, "intValue"), "10") == 0);
    v = find_attr(attrs, "gen_ai.usage.reasoning_tokens");
    assert(v && strcmp(csilk_json_get_string(v, "intValue"), "5") == 0);
    v = find_attr(attrs, "pico.cost_usd");
    assert(v && fabs(csilk_json_get_number(v, "doubleValue") - 0.123) < 1e-9);
    v = find_attr(attrs, "pico.latency_ms");
    assert(v && strcmp(csilk_json_get_string(v, "intValue"), "500") == 0);
    v = find_attr(attrs, "pico.first_token_ms");
    assert(v && strcmp(csilk_json_get_string(v, "intValue"), "42") == 0);
    v = find_attr(attrs, "pico.finish_reason");
    assert(v && strcmp(csilk_json_get_string(v, "stringValue"), "stop") == 0);
    v = find_attr(attrs, "gen_ai.prompt");
    assert(v && strcmp(csilk_json_get_string(v, "stringValue"), "hello prompt") == 0);
    v = find_attr(attrs, "gen_ai.completion");
    assert(v && strcmp(csilk_json_get_string(v, "stringValue"), "world answer") == 0);
    const csilk_json_t* status = csilk_json_get(root_span, "status");
    assert(csilk_json_get_int(status, "code") == 2);
    assert(strcmp(csilk_json_get_string(status, "message"), "upstream boom") == 0);

    const csilk_json_t* child1 = csilk_json_array_get(spans, 1);
    const csilk_json_t* child2 = csilk_json_array_get(spans, 2);
    assert(strcmp(csilk_json_get_string(child1, "name"), "read_file") == 0);
    assert(csilk_json_get_int(child1, "kind") == 1);
    assert(strcmp(csilk_json_get_string(child1, "parentSpanId"), root_span_id) == 0);
    assert(strcmp(csilk_json_get_string(child1, "traceId"),
                  csilk_json_get_string(root_span, "traceId")) == 0);
    assert(strcmp(csilk_json_get_string(child1, "startTimeUnixNano"), "1000000000") == 0);
    assert(strcmp(csilk_json_get_string(child1, "endTimeUnixNano"), "1012000000") == 0);
    assert(csilk_json_get_int(csilk_json_get(child1, "status"), "code") == 1);
    v = find_attr(csilk_json_get(child1, "attributes"), "tool.output_bytes");
    assert(v && strcmp(csilk_json_get_string(v, "intValue"), "34") == 0);
    assert(strcmp(csilk_json_get_string(child2, "name"), "shell_exec") == 0);
    assert(strcmp(csilk_json_get_string(child2, "startTimeUnixNano"), "1012000000") == 0);
    assert(strcmp(csilk_json_get_string(child2, "endTimeUnixNano"), "1017000000") == 0);
    assert(csilk_json_get_int(csilk_json_get(child2, "status"), "code") == 2);
    csilk_json_free(root);
    free(payload);

    payload = ai_otel_build_traces_payload_json(t, NULL);
    assert(payload != NULL);
    assert(strstr(payload, "\"gen_ai.prompt\"") == NULL);
    assert(strstr(payload, "\"gen_ai.completion\"") == NULL);
    assert(strstr(payload, "\"service.name\"") != NULL);
    assert(strstr(payload, "\"pico-agent\"") != NULL);
    free(payload);
    ai_trace_destroy(t);
    ai_trace_destroy(NULL);
    printf("[PASS] OTLP traces payload structure, attrs, error status and tool spans\n");
}

static void
test_otel_metrics_payload(void)
{
    ai_trace_t* t = make_sample_trace();
    ai_otel_config_t cfg = {0};
    strcpy(cfg.service_name, "svc-metrics");
    assert(ai_otel_build_metrics_payload_json(NULL, &cfg) == NULL);

    char* payload = ai_otel_build_metrics_payload_json(t, &cfg);
    assert(payload != NULL);
    csilk_json_t* root = csilk_json_parse(payload);
    assert(root != NULL);
    const csilk_json_t* rmetrics = csilk_json_get(root, "resourceMetrics");
    assert(csilk_json_array_size(rmetrics) == 1);
    const csilk_json_t* rm = csilk_json_array_get(rmetrics, 0);
    const csilk_json_t* sm = csilk_json_array_get(csilk_json_get(rm, "scopeMetrics"), 0);
    const csilk_json_t* metrics = csilk_json_get(sm, "metrics");
    assert(csilk_json_array_size(metrics) == 7);

    static const char* token_units[4] = {"input", "output", "cached_input", "reasoning"};
    static const double token_vals[4] = {100.0, 20.0, 10.0, 5.0};
    for (int i = 0; i < 4; i++) {
        const csilk_json_t* m = csilk_json_array_get(metrics, (size_t)i);
        assert(strcmp(csilk_json_get_string(m, "name"), "gen_ai.client.token.usage") == 0);
        assert(strcmp(csilk_json_get_string(m, "unit"), "token") == 0);
        const csilk_json_t* sum = csilk_json_get(m, "sum");
        assert(csilk_json_get_int(sum, "aggregationTemporality") == 1);
        assert(csilk_json_get_bool(sum, "isMonotonic"));
        const csilk_json_t* dp = csilk_json_array_get(csilk_json_get(sum, "dataPoints"), 0);
        assert(strcmp(csilk_json_get_string(dp, "timeUnixNano"), "1500000000") == 0);
        assert(fabs(csilk_json_get_number(dp, "asDouble") - token_vals[i]) < 1e-9);
        const csilk_json_t* attrs = csilk_json_get(dp, "attributes");
        const csilk_json_t* tt = find_attr(attrs, "gen_ai.token.type");
        const csilk_json_t* model = find_attr(attrs, "gen_ai.request.model");
        assert(tt && strcmp(csilk_json_get_string(tt, "stringValue"), token_units[i]) == 0);
        assert(model && strcmp(csilk_json_get_string(model, "stringValue"), "gpt-test") == 0);
    }

    const csilk_json_t* dur = csilk_json_array_get(metrics, 4);
    assert(strcmp(csilk_json_get_string(dur, "name"), "gen_ai.client.operation.duration") == 0);
    assert(strcmp(csilk_json_get_string(dur, "unit"), "ms") == 0);
    const csilk_json_t* ddp =
        csilk_json_array_get(csilk_json_get(csilk_json_get(dur, "sum"), "dataPoints"), 0);
    assert(fabs(csilk_json_get_number(ddp, "asDouble") - 500.0) < 1e-9);

    const csilk_json_t* cost = csilk_json_array_get(metrics, 5);
    assert(strcmp(csilk_json_get_string(cost, "name"), "pico.agent.cost.usd") == 0);
    assert(strcmp(csilk_json_get_string(cost, "unit"), "USD") == 0);
    const csilk_json_t* cdp =
        csilk_json_array_get(csilk_json_get(csilk_json_get(cost, "sum"), "dataPoints"), 0);
    assert(fabs(csilk_json_get_number(cdp, "asDouble") - 0.123) < 1e-9);

    const csilk_json_t* calls = csilk_json_array_get(metrics, 6);
    assert(strcmp(csilk_json_get_string(calls, "name"), "pico.agent.tool.calls") == 0);
    assert(strcmp(csilk_json_get_string(calls, "unit"), "1") == 0);
    const csilk_json_t* tdp =
        csilk_json_array_get(csilk_json_get(csilk_json_get(calls, "sum"), "dataPoints"), 0);
    assert(fabs(csilk_json_get_number(tdp, "asDouble") - 2.0) < 1e-9);

    csilk_json_free(root);
    free(payload);
    ai_trace_destroy(t);
    printf("[PASS] OTLP metrics payload token/duration/cost/tool-call points\n");
}

int
main(void)
{
    test_span_lifecycle();
    test_otel_traces_payload();
    test_otel_metrics_payload();
    printf("ALL ai-trace tests PASSED\n");
    return 0;
}
