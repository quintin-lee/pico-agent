#include "services/ai/trace/otel.h"
#include "common/http_safety.h"

#include <ctype.h>
#include <curl/curl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define OTEL_QUEUE_CAP 64

typedef struct {
    char* traces_json;
    char* metrics_json;
} otel_job_t;

static pthread_mutex_t  s_otel_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   s_otel_cond = PTHREAD_COND_INITIALIZER;
static ai_otel_config_t s_otel_cfg;
static otel_job_t       s_otel_q[OTEL_QUEUE_CAP];
static size_t           s_q_head = 0;
static size_t           s_q_tail = 0;
static size_t           s_q_count = 0;
static bool             s_worker_started = false;
static bool             s_worker_stop = false;
static pthread_t        s_worker_tid;

static void
expand_env_vars(const char* src, char* dst, size_t cap)
{
    if (!dst || cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }
    size_t pos = 0;
    for (const char* p = src; *p && pos + 1 < cap;) {
        if (p[0] == '$' && p[1] == '{') {
            const char* end = strchr(p + 2, '}');
            if (end && end > p + 2 && (size_t)(end - (p + 2)) < 128) {
                char   vname[128];
                size_t vlen = (size_t)(end - (p + 2));
                memcpy(vname, p + 2, vlen);
                vname[vlen] = '\0';
                const char* val = getenv(vname);
                if (val) {
                    size_t n = strlen(val);
                    if (n > cap - 1 - pos) {
                        n = cap - 1 - pos;
                    }
                    memcpy(dst + pos, val, n);
                    pos += n;
                }
                p = end + 1;
                continue;
            }
        }
        dst[pos++] = *p++;
    }
    dst[pos] = '\0';
}

static void
resolve_endpoints(const ai_otel_config_t* cfg,
                  char*                   out_traces,
                  size_t                  traces_cap,
                  char*                   out_metrics,
                  size_t                  metrics_cap)
{
    if (out_traces && traces_cap > 0) {
        if (cfg->traces_endpoint[0]) {
            snprintf(out_traces, traces_cap, "%s", cfg->traces_endpoint);
        } else if (cfg->endpoint[0]) {
            char   base[512];
            size_t len = strlen(cfg->endpoint);
            while (len > 0 && cfg->endpoint[len - 1] == '/') {
                len--;
            }
            if (len >= sizeof(base)) {
                len = sizeof(base) - 1;
            }
            memcpy(base, cfg->endpoint, len);
            base[len] = '\0';
            if (len >= 10 && strcmp(base + len - 10, "/v1/traces") == 0) {
                snprintf(out_traces, traces_cap, "%s", base);
            } else {
                snprintf(out_traces, traces_cap, "%s/v1/traces", base);
            }
        } else {
            out_traces[0] = '\0';
        }
    }
    if (out_metrics && metrics_cap > 0) {
        if (cfg->metrics_endpoint[0]) {
            snprintf(out_metrics, metrics_cap, "%s", cfg->metrics_endpoint);
        } else if (cfg->endpoint[0]) {
            char   base[512];
            size_t len = strlen(cfg->endpoint);
            while (len > 0 && cfg->endpoint[len - 1] == '/') {
                len--;
            }
            if (len >= sizeof(base)) {
                len = sizeof(base) - 1;
            }
            memcpy(base, cfg->endpoint, len);
            base[len] = '\0';
            if (len >= 11 && strcmp(base + len - 11, "/v1/metrics") == 0) {
                snprintf(out_metrics, metrics_cap, "%s", base);
            } else if (len >= 10 && strcmp(base + len - 10, "/v1/traces") == 0) {
                base[len - 10] = '\0';
                snprintf(out_metrics, metrics_cap, "%s/v1/metrics", base);
            } else {
                snprintf(out_metrics, metrics_cap, "%s/v1/metrics", base);
            }
        } else {
            out_metrics[0] = '\0';
        }
    }
}

static size_t
otel_curl_discard_cb(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    (void)ptr;
    (void)userdata;
    return size * nmemb;
}

static void
otel_http_post_json(const char* url, const char* body, const ai_otel_config_t* cfg)
{
    if (!url || !url[0] || !body || !body[0]) {
        return;
    }
    char url_buf[544];
    snprintf(url_buf, sizeof(url_buf), "%s", url);
    char resolve_entry[512] = {0};
    if (mf_http_validate_and_resolve_url(
            url_buf, sizeof(url_buf), true /* allow_local for localhost:4318 */, false, resolve_entry, sizeof(resolve_entry)) != 0) {
        return;
    }
    CURL* curl = curl_easy_init();
    if (!curl) {
        return;
    }
    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    if (cfg) {
        for (size_t i = 0; i < cfg->header_count && i < AI_OTEL_MAX_HEADERS; i++) {
            if (!cfg->header_keys[i][0] ||
                strpbrk(cfg->header_keys[i], "\r\n") != NULL ||
                strpbrk(cfg->header_vals[i], "\r\n") != NULL) {
                continue;
            }
            char hline[384];
            snprintf(hline, sizeof(hline), "%s: %s", cfg->header_keys[i], cfg->header_vals[i]);
            headers = curl_slist_append(headers, hline);
            explicit_bzero(hline, sizeof(hline));
        }
    }
    curl_easy_setopt(curl, CURLOPT_URL, url_buf);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, otel_curl_discard_cb);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 1500L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 3000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    struct curl_slist* resolve_list = mf_http_curl_apply_security(curl, resolve_entry, NULL, false);
    (void)curl_easy_perform(curl);
    if (resolve_list) {
        curl_slist_free_all(resolve_list);
    }
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
}

static void*
otel_worker_main(void* arg)
{
    (void)arg;
    for (;;) {
        otel_job_t       job = {0};
        ai_otel_config_t cfg_snap;
        pthread_mutex_lock(&s_otel_lock);
        while (s_q_count == 0 && !s_worker_stop) {
            pthread_cond_wait(&s_otel_cond, &s_otel_lock);
        }
        if (s_q_count == 0 && s_worker_stop) {
            pthread_mutex_unlock(&s_otel_lock);
            break;
        }
        job = s_otel_q[s_q_head];
        s_otel_q[s_q_head].traces_json = NULL;
        s_otel_q[s_q_head].metrics_json = NULL;
        s_q_head = (s_q_head + 1) % OTEL_QUEUE_CAP;
        s_q_count--;
        cfg_snap = s_otel_cfg;
        pthread_mutex_unlock(&s_otel_lock);

        char t_url[544] = {0};
        char m_url[544] = {0};
        resolve_endpoints(&cfg_snap, t_url, sizeof(t_url), m_url, sizeof(m_url));
        if (job.traces_json && t_url[0]) {
            otel_http_post_json(t_url, job.traces_json, &cfg_snap);
        }
        if (job.metrics_json && m_url[0]) {
            otel_http_post_json(m_url, job.metrics_json, &cfg_snap);
        }
        free(job.traces_json);
        free(job.metrics_json);
    }
    return NULL;
}

static void
parse_env_headers(const char* raw, ai_otel_config_t* cfg)
{
    if (!raw || !raw[0] || !cfg) {
        return;
    }
    char  buf[1024];
    snprintf(buf, sizeof(buf), "%s", raw);
    char* save = NULL;
    for (char* tok = strtok_r(buf, ",", &save);
         tok && cfg->header_count < AI_OTEL_MAX_HEADERS;
         tok = strtok_r(NULL, ",", &save)) {
        while (*tok && isspace((unsigned char)*tok)) {
            tok++;
        }
        char* eq = strchr(tok, '=');
        if (!eq || eq == tok) {
            continue;
        }
        *eq = '\0';
        char* val = eq + 1;
        size_t idx = cfg->header_count++;
        snprintf(cfg->header_keys[idx], sizeof(cfg->header_keys[idx]), "%s", tok);
        expand_env_vars(val, cfg->header_vals[idx], sizeof(cfg->header_vals[idx]));
    }
}

static void
load_env_defaults(ai_otel_config_t* cfg)
{
    const char* exp = getenv("PICO_AGENT_OTEL_EXPORTER");
    const char* ep = getenv("OTEL_EXPORTER_OTLP_ENDPOINT");
    const char* tep = getenv("OTEL_EXPORTER_OTLP_TRACES_ENDPOINT");
    const char* mep = getenv("OTEL_EXPORTER_OTLP_METRICS_ENDPOINT");
    const char* svc = getenv("OTEL_SERVICE_NAME");
    const char* envn = getenv("OTEL_ENVIRONMENT");
    const char* hdrs = getenv("OTEL_EXPORTER_OTLP_HEADERS");
    const char* logp = getenv("PICO_AGENT_OTEL_LOG_USER_PROMPT");

    if (!cfg->endpoint[0] && ep && ep[0]) {
        snprintf(cfg->endpoint, sizeof(cfg->endpoint), "%s", ep);
    }
    if (!cfg->traces_endpoint[0] && tep && tep[0]) {
        snprintf(cfg->traces_endpoint, sizeof(cfg->traces_endpoint), "%s", tep);
    }
    if (!cfg->metrics_endpoint[0] && mep && mep[0]) {
        snprintf(cfg->metrics_endpoint, sizeof(cfg->metrics_endpoint), "%s", mep);
    }
    if (!cfg->service_name[0]) {
        snprintf(cfg->service_name, sizeof(cfg->service_name), "%s", (svc && svc[0]) ? svc : "pico-agent");
    }
    if (!cfg->environment[0] && envn && envn[0]) {
        snprintf(cfg->environment, sizeof(cfg->environment), "%s", envn);
    }
    if (cfg->header_count == 0 && hdrs && hdrs[0]) {
        parse_env_headers(hdrs, cfg);
    }
    if (!cfg->log_user_prompt && logp && (strcmp(logp, "1") == 0 || strcasecmp(logp, "true") == 0)) {
        cfg->log_user_prompt = true;
    }
    if (!cfg->enabled && exp && strcasecmp(exp, "otlp-http") == 0) {
        cfg->enabled = true;
        if (!cfg->endpoint[0] && !cfg->traces_endpoint[0] && !cfg->metrics_endpoint[0]) {
            snprintf(cfg->endpoint, sizeof(cfg->endpoint), "http://127.0.0.1:4318");
        }
    }
    if (cfg->enabled && !cfg->endpoint[0] && !cfg->traces_endpoint[0] && !cfg->metrics_endpoint[0]) {
        snprintf(cfg->endpoint, sizeof(cfg->endpoint), "http://127.0.0.1:4318");
    }
}

void
ai_otel_configure(const ai_otel_config_t* cfg)
{
    ai_otel_config_t next;
    memset(&next, 0, sizeof(next));
    if (cfg) {
        next = *cfg;
        for (size_t i = 0; i < next.header_count && i < AI_OTEL_MAX_HEADERS; i++) {
            char exp_val[256];
            expand_env_vars(next.header_vals[i], exp_val, sizeof(exp_val));
            snprintf(next.header_vals[i], sizeof(next.header_vals[i]), "%s", exp_val);
        }
    }
    load_env_defaults(&next);

    pthread_mutex_lock(&s_otel_lock);
    s_otel_cfg = next;
    if (next.enabled && !s_worker_started) {
        s_worker_stop = false;
        if (pthread_create(&s_worker_tid, NULL, otel_worker_main, NULL) == 0) {
            s_worker_started = true;
        }
    }
    pthread_mutex_unlock(&s_otel_lock);
}

void
ai_otel_init_from_env(void)
{
    ai_otel_configure(NULL);
}

bool
ai_otel_is_enabled(void)
{
    pthread_mutex_lock(&s_otel_lock);
    bool en = s_otel_cfg.enabled;
    pthread_mutex_unlock(&s_otel_lock);
    return en;
}

bool
ai_otel_log_user_prompt_enabled(void)
{
    pthread_mutex_lock(&s_otel_lock);
    bool v = s_otel_cfg.enabled && s_otel_cfg.log_user_prompt;
    pthread_mutex_unlock(&s_otel_lock);
    return v;
}

void
ai_otel_export_trace(const ai_trace_t* trace)
{
    if (!trace) {
        return;
    }
    ai_otel_config_t cfg_snap;
    pthread_mutex_lock(&s_otel_lock);
    if (!s_otel_cfg.enabled) {
        pthread_mutex_unlock(&s_otel_lock);
        return;
    }
    cfg_snap = s_otel_cfg;
    pthread_mutex_unlock(&s_otel_lock);

    char* tj = ai_otel_build_traces_payload_json(trace, &cfg_snap);
    char* mj = ai_otel_build_metrics_payload_json(trace, &cfg_snap);
    if (!tj && !mj) {
        return;
    }

    pthread_mutex_lock(&s_otel_lock);
    if (!s_otel_cfg.enabled || !s_worker_started || s_worker_stop || s_q_count >= OTEL_QUEUE_CAP) {
        pthread_mutex_unlock(&s_otel_lock);
        free(tj);
        free(mj);
        return;
    }
    s_otel_q[s_q_tail].traces_json = tj;
    s_otel_q[s_q_tail].metrics_json = mj;
    s_q_tail = (s_q_tail + 1) % OTEL_QUEUE_CAP;
    s_q_count++;
    pthread_cond_signal(&s_otel_cond);
    pthread_mutex_unlock(&s_otel_lock);
}

void
ai_otel_flush_and_shutdown(int timeout_ms)
{
    pthread_mutex_lock(&s_otel_lock);
    if (!s_worker_started) {
        for (size_t i = 0; i < s_q_count; i++) {
            size_t idx = (s_q_head + i) % OTEL_QUEUE_CAP;
            free(s_otel_q[idx].traces_json);
            free(s_otel_q[idx].metrics_json);
            s_otel_q[idx].traces_json = NULL;
            s_otel_q[idx].metrics_json = NULL;
        }
        s_q_count = 0;
        s_q_head = s_q_tail = 0;
        pthread_mutex_unlock(&s_otel_lock);
        return;
    }
    s_worker_stop = true;
    pthread_cond_broadcast(&s_otel_cond);
    pthread_t tid = s_worker_tid;
    pthread_mutex_unlock(&s_otel_lock);

    (void)timeout_ms;
    (void)pthread_join(tid, NULL);

    pthread_mutex_lock(&s_otel_lock);
    s_worker_started = false;
    s_worker_stop = false;
    for (size_t i = 0; i < s_q_count; i++) {
        size_t idx = (s_q_head + i) % OTEL_QUEUE_CAP;
        free(s_otel_q[idx].traces_json);
        free(s_otel_q[idx].metrics_json);
        s_otel_q[idx].traces_json = NULL;
        s_otel_q[idx].metrics_json = NULL;
    }
    s_q_count = 0;
    s_q_head = s_q_tail = 0;
    pthread_mutex_unlock(&s_otel_lock);
}
