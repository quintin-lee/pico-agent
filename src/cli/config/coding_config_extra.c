#include "cli/config/coding_config_priv.h"
#include "services/ai/trace/otel.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

static void
apply_otel_object(const csilk_json_t* ot, pico_coding_config_t* cfg)
{
    if (!ot || !csilk_json_is_object(ot) || !cfg) {
        return;
    }
    const char* s = csilk_json_get_string(ot, "environment");
    if (s && s[0]) {
        snprintf(cfg->otel_environment, sizeof(cfg->otel_environment), "%s", s);
    }
    s = csilk_json_get_string(ot, "service_name");
    if (s && s[0]) {
        snprintf(cfg->otel_service_name, sizeof(cfg->otel_service_name), "%s", s);
    }
    s = csilk_json_get_string(ot, "endpoint");
    if (s && s[0]) {
        snprintf(cfg->otel_endpoint, sizeof(cfg->otel_endpoint), "%s", s);
    }
    s = csilk_json_get_string(ot, "traces_endpoint");
    if (s && s[0]) {
        snprintf(cfg->otel_traces_endpoint, sizeof(cfg->otel_traces_endpoint), "%s", s);
    }
    s = csilk_json_get_string(ot, "metrics_endpoint");
    if (s && s[0]) {
        snprintf(cfg->otel_metrics_endpoint, sizeof(cfg->otel_metrics_endpoint), "%s", s);
    }
    const csilk_json_t* lp = csilk_json_get(ot, "log_user_prompt");
    if (lp && csilk_json_is_bool(lp)) {
        cfg->otel_log_user_prompt = csilk_json_bool_value(lp);
    }

    const csilk_json_t* hdrs = csilk_json_get_object(ot, "headers");
    if (hdrs && csilk_json_is_object(hdrs)) {
        cfg->otel_header_count = 0;
        size_t hn = csilk_json_object_size(hdrs);
        for (size_t hi = 0; hi < hn && cfg->otel_header_count < AI_OTEL_MAX_HEADERS; hi++) {
            const char*         hk = csilk_json_object_key(hdrs, hi);
            const csilk_json_t* hv = csilk_json_object_val(hdrs, hi);
            const char*         vs = hv ? csilk_json_string_value(hv) : NULL;
            if (hk && hk[0] && vs) {
                size_t idx = cfg->otel_header_count++;
                snprintf(cfg->otel_header_keys[idx], sizeof(cfg->otel_header_keys[idx]), "%s", hk);
                snprintf(cfg->otel_header_vals[idx], sizeof(cfg->otel_header_vals[idx]), "%s", vs);
            }
        }
    }

    const csilk_json_t* exp = csilk_json_get(ot, "exporter");
    if (exp && csilk_json_is_string(exp)) {
        const char* ev = csilk_json_string_value(exp);
        if (ev && ev[0]) {
            snprintf(cfg->otel_exporter, sizeof(cfg->otel_exporter), "%s", ev);
        }
    } else if (exp && csilk_json_is_object(exp)) {
        const csilk_json_t* http = csilk_json_get_object(exp, "otlp-http");
        if (!http) {
            http = csilk_json_get_object(exp, "otlp_http");
        }
        if (http && csilk_json_is_object(http)) {
            snprintf(cfg->otel_exporter, sizeof(cfg->otel_exporter), "otlp-http");
            apply_otel_object(http, cfg);
        }
    }
}

void
pico_cfg_apply_extra_layer(const csilk_json_t* obj, pico_coding_config_t* cfg, bool restricted)
{
    if (!obj || !csilk_json_is_object(obj) || !cfg) {
        return;
    }

    const csilk_json_t* feats = csilk_json_get_object(obj, "features");
    if (feats && csilk_json_is_object(feats)) {
        const csilk_json_t* fv = csilk_json_get(feats, "memories");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_memories_enabled = true;
            cfg->memories_enabled = csilk_json_bool_value(fv);
        }
    }

    const csilk_json_t* mem = csilk_json_get_object(obj, "memories");
    if (mem && csilk_json_is_object(mem)) {
        const csilk_json_t* mv = csilk_json_get(mem, "enabled");
        if (mv && csilk_json_is_bool(mv)) {
            cfg->has_memories_enabled = true;
            cfg->memories_enabled = csilk_json_bool_value(mv);
        }
        mv = csilk_json_get(mem, "max_bytes");
        if (mv && csilk_json_is_number(mv)) {
            int mb = (int)csilk_json_int_value(mv);
            if (mb >= 512 && mb <= 32768) {
                cfg->memories_max_bytes = mb;
            }
        }
    }

    const csilk_json_t* otel = csilk_json_get_object(obj, "otel");
    if (otel && csilk_json_is_object(otel)) {
        if (restricted) {
            /* Untrusted workspace must NEVER hijack OTLP export destination */
            cfg->workspace_trust_restricted = true;
        } else {
            apply_otel_object(otel, cfg);
        }
    }
}

void
pico_coding_config_apply_otel(const pico_coding_config_t* cfg)
{
    ai_otel_config_t ocfg;
    memset(&ocfg, 0, sizeof(ocfg));
    if (cfg) {
        if (cfg->otel_exporter[0] &&
            (strcasecmp(cfg->otel_exporter, "otlp-http") == 0 ||
             strcasecmp(cfg->otel_exporter, "otlp_http") == 0)) {
            ocfg.enabled = true;
        }
        snprintf(ocfg.endpoint, sizeof(ocfg.endpoint), "%s", cfg->otel_endpoint);
        snprintf(ocfg.traces_endpoint, sizeof(ocfg.traces_endpoint), "%s", cfg->otel_traces_endpoint);
        snprintf(ocfg.metrics_endpoint, sizeof(ocfg.metrics_endpoint), "%s", cfg->otel_metrics_endpoint);
        snprintf(ocfg.service_name, sizeof(ocfg.service_name), "%s", cfg->otel_service_name);
        snprintf(ocfg.environment, sizeof(ocfg.environment), "%s", cfg->otel_environment);
        ocfg.log_user_prompt = cfg->otel_log_user_prompt;
        ocfg.header_count = cfg->otel_header_count;
        for (size_t i = 0; i < cfg->otel_header_count && i < AI_OTEL_MAX_HEADERS; i++) {
            snprintf(ocfg.header_keys[i], sizeof(ocfg.header_keys[i]), "%s", cfg->otel_header_keys[i]);
            snprintf(ocfg.header_vals[i], sizeof(ocfg.header_vals[i]), "%s", cfg->otel_header_vals[i]);
        }
    }
    ai_otel_configure(&ocfg);
}
