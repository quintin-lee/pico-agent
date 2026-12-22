#include "services/ai/memory/embedding_client.h"
#include "services/ai/memory/embedding_internal.h"
#include "common/http_safety.h"
#include "services/ai/model/provider.h"
#include "csilk/csilk.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool
extract_url_host(const char* url, char* host_out, size_t host_cap)
{
    if (!url || !host_out || host_cap < 2) {
        return false;
    }
    host_out[0] = '\0';
    const char* p = NULL;
    if (strncmp(url, "https://", 8) == 0) {
        p = url + 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        p = url + 7;
    } else {
        return false;
    }
    if (*p == '[') {
        p++;
        const char* endb = strchr(p, ']');
        if (!endb) {
            return false;
        }
        size_t len = (size_t)(endb - p);
        if (len == 0 || len >= host_cap) {
            return false;
        }
        memcpy(host_out, p, len);
        host_out[len] = '\0';
        return true;
    }
    size_t i = 0;
    while (p[i] && p[i] != '/' && p[i] != ':' && p[i] != '?' && p[i] != '#' && i + 1 < host_cap) {
        host_out[i] = p[i];
        i++;
    }
    host_out[i] = '\0';
    return i > 0;
}

bool
ai_embedding_is_local_endpoint_ex(const char* base_url,
                                  const char* provider_id,
                                  const char* explicit_driver)
{
    /* 基于实际 base_url 判定：公网 URL 即使 provider_id/driver 为 "ollama" 也视为外传，
     * 不再因 provider_id == "ollama" 忽略公网 URL 的安全风险 */
    if (mf_http_is_local_url(base_url)) {
        return true;
    }
    /* 省略 base_url 且解析驱动为 ollama → 默认走本地 11434 */
    if (!base_url || !base_url[0]) {
        if ((explicit_driver && explicit_driver[0]) || (provider_id && provider_id[0])) {
            const char* drv = ai_model_resolve_driver_ex(explicit_driver, provider_id, NULL);
            return drv != NULL && strcmp(drv, "ollama") == 0;
        }
        return false;
    }
    /* 有 base_url 但不是本地（公网）→ 非本地 */
    return false;
}

bool
ai_embedding_is_local_endpoint(const char* base_url, const char* provider_id)
{
    return ai_embedding_is_local_endpoint_ex(base_url, provider_id, NULL);
}

void
ai_embedding_resolve_endpoint(const ai_config_t*        cfg,
                                const ai_vector_config_t* vcfg,
                                ai_embedding_endpoint_t*  out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));

    ai_vector_config_t eff;
    ai_vector_config_resolve_effective(vcfg ? vcfg : (cfg ? &cfg->vector : NULL), &eff);

    const ai_provider_t* prov = NULL;
    if (cfg && eff.embedding_provider[0]) {
        prov = ai_config_find_provider(cfg, eff.embedding_provider);
    } else if (cfg && !eff.embedding_base_url[0] && eff.embedding_model[0] &&
               cfg->default_provider[0]) {
        prov = ai_config_find_provider(cfg, cfg->default_provider);
    }

    if (eff.embedding_provider[0]) {
        snprintf(out->provider_id, sizeof(out->provider_id), "%s", eff.embedding_provider);
    } else if (prov) {
        snprintf(out->provider_id, sizeof(out->provider_id), "%s", prov->id);
    }

    if (eff.embedding_base_url[0]) {
        snprintf(out->base_url, sizeof(out->base_url), "%s", eff.embedding_base_url);
    } else if (prov) {
        if (prov->base_url[0]) {
            snprintf(out->base_url, sizeof(out->base_url), "%s", prov->base_url);
        } else {
            const char* drv = ai_provider_resolve_driver(prov);
            snprintf(out->base_url,
                     sizeof(out->base_url),
                     "%s",
                     (drv && strcmp(drv, "ollama") == 0) ? "http://localhost:11434/v1"
                                                         : "https://api.openai.com/v1");
        }
    }

    if (eff.embedding_api_key[0]) {
        snprintf(out->api_key, sizeof(out->api_key), "%s", eff.embedding_api_key);
    } else if (prov) {
        (void)ai_provider_resolve_api_key(prov, out->api_key, sizeof(out->api_key));
    }

    if (eff.embedding_model[0]) {
        snprintf(out->model, sizeof(out->model), "%s", eff.embedding_model);
    } else if (out->base_url[0]) {
        const char* resolved_drv_tmp =
            prov ? ai_provider_resolve_driver(prov)
                 : ai_model_resolve_driver(out->provider_id, out->base_url);
        bool local_hint =
            ai_embedding_is_local_endpoint_ex(out->base_url, out->provider_id, resolved_drv_tmp);
        snprintf(out->model,
                 sizeof(out->model),
                 "%s",
                 local_hint ? "bge-m3" : "text-embedding-3-small");
    }

    const char* resolved_drv =
        prov ? ai_provider_resolve_driver(prov)
             : ai_model_resolve_driver(out->provider_id, out->base_url);
    snprintf(out->driver, sizeof(out->driver), "%s", resolved_drv ? resolved_drv : "");

    out->is_local =
        ai_embedding_is_local_endpoint_ex(out->base_url, out->provider_id, out->driver);
    out->configured = (out->base_url[0] != '\0' && out->model[0] != '\0');
    explicit_bzero(eff.api_key, sizeof(eff.api_key));
    explicit_bzero(eff.embedding_api_key, sizeof(eff.embedding_api_key));
}

bool
ai_embedding_allowed_for_privacy(ai_privacy_mode_t mode, const ai_embedding_endpoint_t* ep)
{
    if (!ep || !ep->configured) {
        return false;
    }
    if (mode == AI_PRIVACY_RATIO_ONLY && !ep->is_local) {
        return false;
    }
    return true;
}

void
ai_embedding_endpoint_clear(ai_embedding_endpoint_t* ep)
{
    if (ep) {
        explicit_bzero(ep, sizeof(*ep));
    }
}

static bool
ends_with_str(const char* s, const char* suffix)
{
    if (!s || !suffix) {
        return false;
    }
    size_t sl = strlen(s);
    size_t su = strlen(suffix);
    return sl >= su && strcmp(s + sl - su, suffix) == 0;
}

static bool
contains_ci(const char* hay, const char* needle)
{
    if (!hay || !needle || !needle[0]) {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char* p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

void
ai_embedding_build_url(const char* base_url, char* url_out, size_t url_cap)
{
    if (!url_out || url_cap == 0) {
        return;
    }
    url_out[0] = '\0';
    if (!base_url || !base_url[0]) {
        return;
    }

    char base[512];
    snprintf(base, sizeof(base), "%s", base_url);
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') {
        base[--blen] = '\0';
    }
    if (blen == 0) {
        return;
    }

    if (ends_with_str(base, "/embeddings")) {
        snprintf(url_out, url_cap, "%s", base);
        return;
    }
    if (ends_with_str(base, "/chat/completions")) {
        blen -= strlen("/chat/completions");
        base[blen] = '\0';
    } else if (ends_with_str(base, "/messages")) {
        blen -= strlen("/messages");
        base[blen] = '\0';
    }

    const char* scheme = strstr(base, "://");
    if (scheme && !strchr(scheme + 3, '/')) {
        snprintf(url_out, url_cap, "%s/v1/embeddings", base);
    } else {
        snprintf(url_out, url_cap, "%s/embeddings", base);
    }
}

bool
ai_embedding_needs_nvidia_input_type(const char* base_url, const char* model)
{
    if (!model || !model[0]) {
        return false;
    }
    if (strncasecmp(model, "nvidia/", 7) == 0) {
        return true;
    }
    if ((contains_ci(model, "nv-embed") || contains_ci(model, "nemotron")) &&
        contains_ci(base_url, "nvidia.com")) {
        return true;
    }
    return false;
}

static void
sanitize_error_snippet(const char* src, char* dst, size_t dst_cap)
{
    if (!dst || dst_cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }
    while (*src && (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n')) {
        src++;
    }
    size_t out_i = 0;
    bool   prev_space = false;
    for (const char* p = src; *p && out_i + 1 < dst_cap; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prev_space && out_i > 0) {
                dst[out_i++] = ' ';
                prev_space = true;
            }
        } else if (c >= 0x20 && c != 0x7f) {
            dst[out_i++] = (char)c;
            prev_space = false;
        }
    }
    while (out_i > 0 && dst[out_i - 1] == ' ') {
        out_i--;
    }
    dst[out_i] = '\0';
}

void
ai_embedding_format_http_error(long        http_code,
                               const char* resp_body,
                               char*       err_buf,
                               size_t      err_sz)
{
    if (!err_buf || err_sz == 0) {
        return;
    }
    char detail[144] = {0};
    if (resp_body && resp_body[0]) {
        csilk_json_t* err_json = csilk_json_parse(resp_body);
        if (err_json) {
            const char*         msg = NULL;
            const csilk_json_t* err_obj = csilk_json_get(err_json, "error");
            if (err_obj && csilk_json_is_object(err_obj)) {
                msg = csilk_json_get_string(err_obj, "message");
            }
            if (!msg || !msg[0]) {
                msg = csilk_json_get_string(err_json, "error");
            }
            if (!msg || !msg[0]) {
                msg = csilk_json_get_string(err_json, "detail");
            }
            if (!msg || !msg[0]) {
                msg = csilk_json_get_string(err_json, "message");
            }
            if (!msg || !msg[0]) {
                msg = csilk_json_get_string(err_json, "title");
            }
            if (msg && msg[0]) {
                sanitize_error_snippet(msg, detail, sizeof(detail));
            }
            csilk_json_free(err_json);
        }
        if (!detail[0]) {
            sanitize_error_snippet(resp_body, detail, sizeof(detail));
        }
    }
    if (detail[0]) {
        snprintf(err_buf, err_sz, "embedding HTTP %ld: %s", http_code, detail);
    } else {
        snprintf(err_buf, err_sz, "embedding HTTP %ld", http_code);
    }
}
