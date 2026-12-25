#include "services/ai/trace/otel.h"
#include "csilk/core/json/json.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static void
otel_random_hex(char* out, size_t nbytes)
{
    static _Atomic uint64_t s_seq = 0;
    uint64_t seq = atomic_fetch_add_explicit(&s_seq, 1, memory_order_relaxed) + 1;
    uint64_t seed = (uint64_t)time(NULL) ^ ((uint64_t)(uintptr_t)&s_seq << 17) ^
                    (seq * 0x9e3779b97f4a7c15ULL);
    static const char k_hex[] = "0123456789abcdef";
    for (size_t i = 0; i < nbytes; i++) {
        seed ^= seed >> 12;
        seed ^= seed << 25;
        seed ^= seed >> 27;
        unsigned int b = (unsigned int)((seed * 0x2545f4914f6cdd1dULL) >> 56);
        out[i * 2] = k_hex[(b >> 4) & 0xfU];
        out[i * 2 + 1] = k_hex[b & 0xfU];
    }
    out[nbytes * 2] = '\0';
}

static void
otel_add_attr_str(csilk_json_t* attrs, const char* key, const char* val)
{
    csilk_json_t* a = csilk_json_object();
    csilk_json_t* v = csilk_json_object();
    csilk_json_add_string(v, "stringValue", val ? val : "");
    csilk_json_add_string(a, "key", key);
    csilk_json_add_object(a, "value", v);
    csilk_json_add_item(attrs, a);
}

static void
otel_add_attr_int(csilk_json_t* attrs, const char* key, int64_t val)
{
    char          num[32];
    snprintf(num, sizeof(num), "%lld", (long long)val);
    csilk_json_t* a = csilk_json_object();
    csilk_json_t* v = csilk_json_object();
    csilk_json_add_string(v, "intValue", num);
    csilk_json_add_string(a, "key", key);
    csilk_json_add_object(a, "value", v);
    csilk_json_add_item(attrs, a);
}

static void
otel_add_attr_double(csilk_json_t* attrs, const char* key, double val)
{
    csilk_json_t* a = csilk_json_object();
    csilk_json_t* v = csilk_json_object();
    csilk_json_add_number(v, "doubleValue", val);
    csilk_json_add_string(a, "key", key);
    csilk_json_add_object(a, "value", v);
    csilk_json_add_item(attrs, a);
}

static csilk_json_t*
otel_build_resource(const ai_otel_config_t* cfg)
{
    csilk_json_t* res = csilk_json_object();
    csilk_json_t* attrs = csilk_json_array();
    otel_add_attr_str(attrs, "service.name", (cfg && cfg->service_name[0]) ? cfg->service_name : "pico-agent");
    if (cfg && cfg->environment[0]) {
        otel_add_attr_str(attrs, "deployment.environment", cfg->environment);
    }
    csilk_json_add_array(res, "attributes", attrs);
    return res;
}

static int64_t
otel_now_unix_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

char*
ai_otel_build_traces_payload_json(const ai_trace_t* trace, const ai_otel_config_t* cfg)
{
    if (!trace) {
        return NULL;
    }
    char trace_id[33];
    char root_span_id[17];
    otel_random_hex(trace_id, 16);
    otel_random_hex(root_span_id, 8);

    int64_t end_ns = trace->end_unix_ns > 0 ? trace->end_unix_ns : otel_now_unix_ns();
    int64_t start_ns = trace->start_unix_ns > 0
                           ? trace->start_unix_ns
                           : (end_ns - (int64_t)(trace->latency_ms > 0 ? trace->latency_ms : 1) * 1000000LL);
    if (end_ns < start_ns) {
        end_ns = start_ns;
    }
    char start_s[32], end_s[32];
    snprintf(start_s, sizeof(start_s), "%lld", (long long)start_ns);
    snprintf(end_s, sizeof(end_s), "%lld", (long long)end_ns);

    csilk_json_t* root = csilk_json_object();
    csilk_json_t* rspans = csilk_json_array();
    csilk_json_t* rs = csilk_json_object();
    csilk_json_add_object(rs, "resource", otel_build_resource(cfg));

    csilk_json_t* sscopes = csilk_json_array();
    csilk_json_t* scope = csilk_json_object();
    csilk_json_t* scope_meta = csilk_json_object();
    csilk_json_add_string(scope_meta, "name", "pico-agent");
    csilk_json_add_object(scope, "scope", scope_meta);

    csilk_json_t* spans = csilk_json_array();
    csilk_json_t* rspan = csilk_json_object();
    csilk_json_add_string(rspan, "traceId", trace_id);
    csilk_json_add_string(rspan, "spanId", root_span_id);
    csilk_json_add_string(rspan, "name", "pico.agent.turn");
    csilk_json_add_int(rspan, "kind", 3); /* SPAN_KIND_CLIENT */
    csilk_json_add_string(rspan, "startTimeUnixNano", start_s);
    csilk_json_add_string(rspan, "endTimeUnixNano", end_s);

    csilk_json_t* attrs = csilk_json_array();
    otel_add_attr_str(attrs, "gen_ai.system", trace->provider[0] ? trace->provider : "unknown");
    otel_add_attr_str(attrs, "gen_ai.request.model", trace->model[0] ? trace->model : "default");
    otel_add_attr_int(attrs, "gen_ai.usage.input_tokens", trace->prompt_tokens);
    otel_add_attr_int(attrs, "gen_ai.usage.output_tokens", trace->completion_tokens);
    otel_add_attr_int(attrs, "gen_ai.usage.cached_input_tokens", trace->cached_tokens);
    otel_add_attr_int(attrs, "gen_ai.usage.reasoning_tokens", trace->reasoning_tokens);
    otel_add_attr_double(attrs, "pico.cost_usd", trace->cost_usd);
    otel_add_attr_int(attrs, "pico.latency_ms", trace->latency_ms);
    otel_add_attr_int(attrs, "pico.first_token_ms", trace->first_token_ms);
    if (trace->finish_reason[0]) {
        otel_add_attr_str(attrs, "pico.finish_reason", trace->finish_reason);
    }
    if (cfg && cfg->log_user_prompt) {
        if (trace->input_messages && trace->input_messages[0]) {
            otel_add_attr_str(attrs, "gen_ai.prompt", trace->input_messages);
        }
        if (trace->output_content && trace->output_content[0]) {
            otel_add_attr_str(attrs, "gen_ai.completion", trace->output_content);
        }
    }
    csilk_json_add_array(rspan, "attributes", attrs);

    csilk_json_t* st = csilk_json_object();
    bool          is_err = (strcmp(trace->status, "ok") != 0);
    csilk_json_add_int(st, "code", is_err ? 2 : 1);
    if (is_err && trace->error_message && trace->error_message[0]) {
        csilk_json_add_string(st, "message", trace->error_message);
    }
    csilk_json_add_object(rspan, "status", st);
    csilk_json_add_item(spans, rspan);

    /* Child tool spans parsed from trace->tool_spans JSON array */
    if (trace->tool_spans[0] == '[') {
        csilk_json_t* tarr = csilk_json_parse(trace->tool_spans);
        if (tarr && csilk_json_is_array(tarr)) {
            int64_t cursor_ns = start_ns;
            size_t  tn = csilk_json_array_size(tarr);
            for (size_t i = 0; i < tn; i++) {
                const csilk_json_t* item = csilk_json_array_get(tarr, i);
                if (!item || !csilk_json_is_object(item)) {
                    continue;
                }
                const char* tname = csilk_json_get_string(item, "name");
                int64_t     lat_ms = csilk_json_get_int(item, "latency_ms");
                int64_t     bytes = (int64_t)csilk_json_get_number(item, "bytes");
                bool        ok = (csilk_json_get_int(item, "ok") != 0);
                int64_t     c_end = cursor_ns + (lat_ms > 0 ? lat_ms : 1) * 1000000LL;
                if (c_end > end_ns) {
                    c_end = end_ns;
                }
                char csid[17], cs_s[32], ce_s[32];
                otel_random_hex(csid, 8);
                snprintf(cs_s, sizeof(cs_s), "%lld", (long long)cursor_ns);
                snprintf(ce_s, sizeof(ce_s), "%lld", (long long)c_end);

                csilk_json_t* cspan = csilk_json_object();
                csilk_json_add_string(cspan, "traceId", trace_id);
                csilk_json_add_string(cspan, "spanId", csid);
                csilk_json_add_string(cspan, "parentSpanId", root_span_id);
                csilk_json_add_string(cspan, "name", tname ? tname : "tool");
                csilk_json_add_int(cspan, "kind", 1);
                csilk_json_add_string(cspan, "startTimeUnixNano", cs_s);
                csilk_json_add_string(cspan, "endTimeUnixNano", ce_s);
                csilk_json_t* cattrs = csilk_json_array();
                otel_add_attr_str(cattrs, "tool.name", tname ? tname : "tool");
                otel_add_attr_int(cattrs, "tool.output_bytes", bytes);
                otel_add_attr_int(cattrs, "tool.latency_ms", lat_ms);
                csilk_json_add_array(cspan, "attributes", cattrs);
                csilk_json_t* cst = csilk_json_object();
                csilk_json_add_int(cst, "code", ok ? 1 : 2);
                csilk_json_add_object(cspan, "status", cst);
                csilk_json_add_item(spans, cspan);
                cursor_ns = c_end;
            }
        }
        csilk_json_free(tarr);
    }

    csilk_json_add_array(scope, "spans", spans);
    csilk_json_add_item(sscopes, scope);
    csilk_json_add_array(rs, "scopeSpans", sscopes);
    csilk_json_add_item(rspans, rs);
    csilk_json_add_array(root, "resourceSpans", rspans);

    char* out = csilk_json_serialize(root, NULL);
    csilk_json_free(root);
    return out;
}

static void
otel_add_sum_metric(csilk_json_t* metrics,
                    const char*   name,
                    const char*   unit,
                    const char*   time_ns,
                    double        val,
                    const char*   token_type,
                    const char*   model)
{
    csilk_json_t* m = csilk_json_object();
    csilk_json_add_string(m, "name", name);
    if (unit && unit[0]) {
        csilk_json_add_string(m, "unit", unit);
    }
    csilk_json_t* sum = csilk_json_object();
    csilk_json_add_int(sum, "aggregationTemporality", 1); /* DELTA */
    csilk_json_add_bool(sum, "isMonotonic", true);
    csilk_json_t* dps = csilk_json_array();
    csilk_json_t* dp = csilk_json_object();
    csilk_json_add_string(dp, "timeUnixNano", time_ns);
    csilk_json_add_number(dp, "asDouble", val);
    csilk_json_t* attrs = csilk_json_array();
    if (token_type && token_type[0]) {
        otel_add_attr_str(attrs, "gen_ai.token.type", token_type);
    }
    if (model && model[0]) {
        otel_add_attr_str(attrs, "gen_ai.request.model", model);
    }
    csilk_json_add_array(dp, "attributes", attrs);
    csilk_json_add_item(dps, dp);
    csilk_json_add_array(sum, "dataPoints", dps);
    csilk_json_add_object(m, "sum", sum);
    csilk_json_add_item(metrics, m);
}

char*
ai_otel_build_metrics_payload_json(const ai_trace_t* trace, const ai_otel_config_t* cfg)
{
    if (!trace) {
        return NULL;
    }
    int64_t end_ns = trace->end_unix_ns > 0 ? trace->end_unix_ns : otel_now_unix_ns();
    char    end_s[32];
    snprintf(end_s, sizeof(end_s), "%lld", (long long)end_ns);
    const char* model = trace->model[0] ? trace->model : "default";

    csilk_json_t* root = csilk_json_object();
    csilk_json_t* rmetrics = csilk_json_array();
    csilk_json_t* rm = csilk_json_object();
    csilk_json_add_object(rm, "resource", otel_build_resource(cfg));
    csilk_json_t* smetrics = csilk_json_array();
    csilk_json_t* scope = csilk_json_object();
    csilk_json_t* scope_meta = csilk_json_object();
    csilk_json_add_string(scope_meta, "name", "pico-agent");
    csilk_json_add_object(scope, "scope", scope_meta);

    csilk_json_t* metrics = csilk_json_array();
    otel_add_sum_metric(metrics, "gen_ai.client.token.usage", "token", end_s, (double)trace->prompt_tokens, "input", model);
    otel_add_sum_metric(metrics, "gen_ai.client.token.usage", "token", end_s, (double)trace->completion_tokens, "output", model);
    otel_add_sum_metric(metrics, "gen_ai.client.token.usage", "token", end_s, (double)trace->cached_tokens, "cached_input", model);
    otel_add_sum_metric(metrics, "gen_ai.client.token.usage", "token", end_s, (double)trace->reasoning_tokens, "reasoning", model);
    otel_add_sum_metric(metrics, "gen_ai.client.operation.duration", "ms", end_s, (double)(trace->latency_ms > 0 ? trace->latency_ms : 0), NULL, model);
    otel_add_sum_metric(metrics, "pico.agent.cost.usd", "USD", end_s, trace->cost_usd, NULL, model);

    size_t tool_calls = 0;
    if (trace->tool_spans[0] == '[') {
        csilk_json_t* tarr = csilk_json_parse(trace->tool_spans);
        if (tarr && csilk_json_is_array(tarr)) {
            tool_calls = csilk_json_array_size(tarr);
        }
        csilk_json_free(tarr);
    }
    otel_add_sum_metric(metrics, "pico.agent.tool.calls", "1", end_s, (double)tool_calls, NULL, model);

    csilk_json_add_array(scope, "metrics", metrics);
    csilk_json_add_item(smetrics, scope);
    csilk_json_add_array(rm, "scopeMetrics", smetrics);
    csilk_json_add_item(rmetrics, rm);
    csilk_json_add_array(root, "resourceMetrics", rmetrics);

    char* out = csilk_json_serialize(root, NULL);
    csilk_json_free(root);
    return out;
}
