#include "services/ai/model/provider.h"
#include "common/http_safety.h"
#include "infrastructure/config/secret.h"
#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static bool
starts_with_ci(const char* s, const char* prefix)
{
    size_t plen = strlen(prefix);
    return s && strncasecmp(s, prefix, plen) == 0;
}

static bool
contains_ci(const char* haystack, const char* needle)
{
    if (!haystack || !needle || !needle[0]) {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char* p = haystack; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

const char*
ai_provider_normalize_driver(const char* driver)
{
    if (!driver || !driver[0]) {
        return NULL;
    }
    if (strcasecmp(driver, "openai") == 0) {
        return "openai";
    }
    if (strcasecmp(driver, "openai_responses") == 0 || strcasecmp(driver, "responses") == 0) {
        return "openai_responses";
    }
    if (strcasecmp(driver, "anthropic") == 0 || strcasecmp(driver, "claude") == 0) {
        return "anthropic";
    }
    if (strcasecmp(driver, "gemini") == 0) {
        return "gemini";
    }
    if (strcasecmp(driver, "dashscope") == 0) {
        return "dashscope";
    }
    if (strcasecmp(driver, "ollama") == 0) {
        return "ollama";
    }
    if (strcasecmp(driver, "auto") == 0) {
        /* Explicit "auto": infer from provider id / base_url, equivalent to clearing the old driver value */
        return "auto";
    }
    return NULL;
}

const char*
ai_model_resolve_driver(const char* provider_id, const char* base_url)
{
    if (provider_id && provider_id[0]) {
        if (strcasecmp(provider_id, "ollama") == 0 || starts_with_ci(provider_id, "ollama-") ||
            starts_with_ci(provider_id, "ollama_")) {
            return "ollama";
        }
        if (strcasecmp(provider_id, "openai_responses") == 0 ||
            strcasecmp(provider_id, "responses") == 0) {
            return "openai_responses";
        }
        if (strcasecmp(provider_id, "anthropic") == 0 || strcasecmp(provider_id, "claude") == 0 ||
            starts_with_ci(provider_id, "anthropic-") ||
            starts_with_ci(provider_id, "anthropic_") || starts_with_ci(provider_id, "claude-") ||
            starts_with_ci(provider_id, "claude_")) {
            return "anthropic";
        }
        if (strcasecmp(provider_id, "gemini") == 0 || starts_with_ci(provider_id, "gemini-") ||
            starts_with_ci(provider_id, "gemini_")) {
            return "gemini";
        }
        if (strcasecmp(provider_id, "dashscope") == 0 ||
            starts_with_ci(provider_id, "dashscope-") ||
            starts_with_ci(provider_id, "dashscope_")) {
            return "dashscope";
        }
    }
    if (base_url && base_url[0]) {
        if (contains_ci(base_url, "api.anthropic.com")) {
            return "anthropic";
        }
        if (contains_ci(base_url, "generativelanguage.googleapis.com")) {
            return "gemini";
        }
        if (contains_ci(base_url, "dashscope.aliyuncs.com")) {
            return "dashscope";
        }
        size_t blen = strlen(base_url);
        while (blen > 0 && base_url[blen - 1] == '/') {
            blen--;
        }
        if (blen >= 10 && strncasecmp(base_url + blen - 10, "/responses", 10) == 0) {
            return "openai_responses";
        }
    }
    return "openai";
}

const char*
ai_model_resolve_driver_ex(const char* explicit_driver,
                           const char* provider_id,
                           const char* base_url)
{
    const char* norm = ai_provider_normalize_driver(explicit_driver);
    if (norm && strcmp(norm, "auto") != 0) {
        return norm;
    }
    /* norm==NULL (field missing) or "auto" both go through inference */
    return ai_model_resolve_driver(provider_id, base_url);
}

const char*
ai_provider_resolve_driver(const ai_provider_t* provider)
{
    if (!provider) {
        return "openai";
    }
    return ai_model_resolve_driver_ex(provider->driver, provider->id, provider->base_url);
}

const ai_provider_t*
ai_model_find_provider(const ai_config_t* cfg, const char* provider_id)
{
    if (!cfg || !cfg->providers) {
        return NULL;
    }
    const char* target = (provider_id && provider_id[0]) ? provider_id : cfg->default_provider;
    for (int i = 0; i < cfg->provider_count; i++) {
        if (strcmp(cfg->providers[i].id, target) == 0) {
            return &cfg->providers[i];
        }
    }
    return cfg->provider_count > 0 ? &cfg->providers[0] : NULL;
}

int
ai_model_build_chat_url(const ai_provider_t* provider, char* out_url, size_t sz)
{
    if (!provider || !out_url || sz == 0) {
        return -1;
    }
    const char* dname = ai_provider_resolve_driver(provider);
    bool        is_anthropic = (strcmp(dname, "anthropic") == 0);
    bool        is_responses = (strcmp(dname, "openai_responses") == 0);
    const char* base = provider->base_url;
    if (!base || !base[0]) {
        base = is_anthropic ? "https://api.anthropic.com/v1" : "https://api.openai.com/v1";
    }

    size_t len = strlen(base);
    while (len > 0 && base[len - 1] == '/') {
        len--;
    }
    if (is_responses && len >= 10 && strncasecmp(base + len - 10, "/responses", 10) == 0) {
        snprintf(out_url, sz, "%.*s", (int)len, base);
        return 0;
    }

    const char* endpoint = is_anthropic ? "messages" : (is_responses ? "responses" : "chat/completions");
    snprintf(out_url, sz, "%.*s/%s", (int)len, base, endpoint);
    return 0;
}

int
ai_model_test_provider(const ai_provider_t* provider, const char* model, char* out_msg, size_t sz)
{
    if (!provider) {
        if (out_msg && sz > 0) {
            snprintf(out_msg, sz, "Provider is not configured");
        }
        return -1;
    }
    (void)model;
    if (out_msg && sz > 0) {
        snprintf(out_msg, sz, "Provider configuration ready: %s", provider->name);
    }
    return 0;
}

static bool
extract_env_ref_name(const char* value, char* out, size_t out_sz)
{
    if (!value || !out || out_sz < 2 || value[0] != '$' || value[1] != '{') {
        return false;
    }
    const char* start = value + 2;
    const char* end = strchr(start, '}');
    if (!end || end == start || end[1] != '\0') {
        return false;
    }
    size_t len = (size_t)(end - start);
    if (len >= out_sz) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)start[i];
        bool          alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
        bool          digit = (c >= '0' && c <= '9');
        if (!(alpha || (i > 0 && digit))) {
            return false;
        }
    }
    memcpy(out, start, len);
    out[len] = '\0';
    return true;
}

int
ai_provider_resolve_api_key(const ai_provider_t* provider, char* out_buf, size_t out_sz)
{
    if (!out_buf || out_sz == 0) {
        return -1;
    }
    explicit_bzero(out_buf, out_sz);
    if (!provider) {
        return -1;
    }
    if (provider->api_key[0] != '\0' &&
        strcmp(provider->api_key, "REPLACE_WITH_YOUR_API_KEY") != 0) {
        char env_name[128];
        if (extract_env_ref_name(provider->api_key, env_name, sizeof(env_name))) {
            const char* sec = config_secret_get(env_name, out_buf, out_sz);
            if (sec && sec[0] != '\0') {
                if (sec != out_buf) {
                    snprintf(out_buf, out_sz, "%s", sec);
                }
                return 0;
            }
            explicit_bzero(out_buf, out_sz);
            return -1;
        }
        snprintf(out_buf, out_sz, "%s", provider->api_key);
        return (out_buf[0] != '\0') ? 0 : -1;
    }
    const char* sec = config_secret_get("AI_API_KEY", out_buf, out_sz);
    if (sec && sec[0] != '\0') {
        if (sec != out_buf) {
            snprintf(out_buf, out_sz, "%s", sec);
        }
        return 0;
    }
    explicit_bzero(out_buf, out_sz);
    return -1;
}

static atomic_bool g_ai_provider_local_runtime_allow_local = false;

void
ai_provider_set_local_runtime_default(bool allow_local)
{
    atomic_store_explicit(&g_ai_provider_local_runtime_allow_local,
                          allow_local,
                          memory_order_relaxed);
}

bool
ai_provider_allow_local(const char* driver_name)
{
    if (driver_name && strcmp(driver_name, "ollama") == 0) {
        return true;
    }
    const char* v = config_secret_get("PICO_AGENT_AI_ALLOW_LOCAL", NULL, 0);
    if (v && v[0]) {
        return strcmp(v, "1") == 0 || strcasecmp(v, "true") == 0;
    }
    return atomic_load_explicit(&g_ai_provider_local_runtime_allow_local,
                                memory_order_relaxed);
}

static bool
extract_provider_url_host(const char* url, char* host_out, size_t host_cap)
{
    if (!url || !host_out || host_cap < 2) {
        return false;
    }
    host_out[0] = '\0';
    const char* p = NULL;
    if (strncasecmp(url, "https://", 8) == 0) {
        p = url + 8;
    } else if (strncasecmp(url, "http://", 7) == 0) {
        p = url + 7;
    } else {
        return false;
    }
    const char* auth_end = p;
    while (*auth_end && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') {
        if (*auth_end == '@') {
            return false;
        }
        auth_end++;
    }
    if (auth_end == p) {
        return false;
    }
    if (*p == '[') {
        p++;
        const char* endb = memchr(p, ']', (size_t)(auth_end - p));
        if (!endb || endb == p) {
            return false;
        }
        size_t len = (size_t)(endb - p);
        if (len >= host_cap) {
            return false;
        }
        memcpy(host_out, p, len);
        host_out[len] = '\0';
        return true;
    }
    size_t i = 0;
    while (p + i < auth_end && p[i] != ':') {
        if (i + 1 >= host_cap) {
            return false;
        }
        host_out[i] = p[i];
        i++;
    }
    host_out[i] = '\0';
    return i > 0;
}

bool
ai_provider_is_local_ollama(const ai_provider_t* provider)
{
    if (!provider) {
        return false;
    }
    const char* drv = ai_provider_resolve_driver(provider);
    if (!drv || strcmp(drv, "ollama") != 0) {
        return false;
    }
    if (!provider->base_url[0]) {
        return true;
    }
    char host[256];
    if (!extract_provider_url_host(provider->base_url, host, sizeof(host))) {
        return false;
    }
    if (mf_http_host_is_private_literal(host)) {
        return true;
    }
    /* A single-label Docker Compose internal service name (e.g. ollama) is treated as local network */
    if (strchr(host, '.') == NULL && strchr(host, ':') == NULL) {
        return true;
    }
    return false;
}
