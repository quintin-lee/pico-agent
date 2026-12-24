#include "services/ai/tools/web_search_internal.h"
#include "services/ai/tools/tool_spec.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/web_search_tool.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char*
exec_web_search(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    if (!args) {
        return strdup("{\"error\":\"invalid_parameters\",\"message\":\"missing query\"}");
    }

    const char* query = csilk_json_get_string(args, "query");
    if (!query || !query[0]) {
        return strdup("{\"error\":\"invalid_parameters\",\"message\":\"query must be non-empty\"}");
    }

    size_t num_results = 5;
    double nr = db_get_num(args, "num_results");
    if (nr >= 1.0 && nr <= 10.0) {
        num_results = (size_t)nr;
    }

    char cur_mode[16];
    pthread_mutex_lock(&pico_ws_cache_lock);
    snprintf(cur_mode, sizeof(cur_mode), "%s", pico_ws_mode);
    pthread_mutex_unlock(&pico_ws_cache_lock);
    if (strcmp(cur_mode, "disabled") == 0) {
        return strdup("{\"error\":\"web_search_disabled\",\"message\":\"web_search is disabled by configuration\"}");
    }
    bool use_cache = (strcmp(cur_mode, "cached") == 0);
    if (use_cache) {
        char* hit = pico_ws_cache_lookup(query, num_results);
        if (hit) {
            return hit;
        }
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        return strdup("{\"error\":\"internal_error\",\"message\":\"curl init failed\"}");
    }
    char* encoded_q = curl_easy_escape(curl, query, (int)strlen(query));
    curl_easy_cleanup(curl);
    if (!encoded_q) {
        return strdup("{\"error\":\"internal_error\",\"message\":\"query encoding failed\"}");
    }

    const volatile bool* cancel_token = ctx ? ctx->cancel_token : NULL;
    if (cancel_token && *cancel_token) {
        curl_free(encoded_q);
        return strdup("{\"error\":\"cancelled\",\"message\":\"The user cancelled this operation\"}");
    }

    csilk_json_t* results_arr = NULL;
    const char*   source = "none";

    /* 1. Optional SearXNG endpoint */
    const char* searx_url = getenv("PICO_AGENT_SEARCH_URL");
    if (searx_url && searx_url[0]) {
        results_arr = pico_ws_search_via_searxng(searx_url, encoded_q, num_results, cancel_token);
        if (cancel_token && *cancel_token) {
            csilk_json_free(results_arr);
            curl_free(encoded_q);
            return strdup("{\"error\":\"cancelled\",\"message\":\"The user cancelled this operation\"}");
        }
        if (results_arr && csilk_json_array_size(results_arr) > 0) {
            source = "searxng";
        }
    }

    /* 2. Optional Brave Search API */
    if (!results_arr || csilk_json_array_size(results_arr) == 0) {
        const char* brave_key = getenv("BRAVE_API_KEY");
        if (brave_key && brave_key[0]) {
            csilk_json_free(results_arr);
            results_arr = pico_ws_search_via_brave(brave_key, encoded_q, num_results, cancel_token);
            if (cancel_token && *cancel_token) {
                csilk_json_free(results_arr);
                curl_free(encoded_q);
                return strdup("{\"error\":\"cancelled\",\"message\":\"The user cancelled this operation\"}");
            }
            if (results_arr && csilk_json_array_size(results_arr) > 0) {
                source = "brave";
            }
        }
    }

    /* 3. DuckDuckGo HTML */
    if (!results_arr || csilk_json_array_size(results_arr) == 0) {
        csilk_json_free(results_arr);
        results_arr = NULL;
        char ddg_url[2048];
        int  dlen = snprintf(
            ddg_url, sizeof(ddg_url), "https://html.duckduckgo.com/html/?q=%s", encoded_q);
        if (dlen > 0 && (size_t)dlen < sizeof(ddg_url)) {
            char*  body = NULL;
            size_t body_len = 0;
            long   http_code = 0;
            int    rc = mf_web_curl_http_get(ddg_url,
                                          DEFAULT_SEARCH_TIMEOUT_MS,
                                          "text/html,application/xhtml+xml",
                                          &body,
                                          &body_len,
                                          &http_code,
                                          cancel_token);
            if (rc == -4 || (cancel_token && *cancel_token)) {
                free(body);
                curl_free(encoded_q);
                return strdup("{\"error\":\"cancelled\",\"message\":\"The user cancelled this operation\"}");
            }
            if (rc == 0 && body && http_code == 200) {
                results_arr = pico_ws_mf_ddg_html_parse(body, num_results);
                if (results_arr && csilk_json_array_size(results_arr) > 0) {
                    source = "duckduckgo";
                }
            }
            free(body);
        }
    }

    /* 4. Bing HTML */
    if (!results_arr || csilk_json_array_size(results_arr) == 0) {
        csilk_json_free(results_arr);
        results_arr = NULL;
        char search_url[2048];
        int  slen =
            snprintf(search_url, sizeof(search_url), "https://www.bing.com/search?q=%s", encoded_q);
        if (slen <= 0 || (size_t)slen >= sizeof(search_url)) {
            curl_free(encoded_q);
            return strdup("{\"error\":\"invalid_parameters\",\"message\":\"query is too long\"}");
        }
        char*  body = NULL;
        size_t body_len = 0;
        long   http_code = 0;
        int    rc = mf_web_curl_http_get(search_url,
                                      DEFAULT_SEARCH_TIMEOUT_MS,
                                      "text/html,application/xhtml+xml",
                                      &body,
                                      &body_len,
                                      &http_code,
                                      cancel_token);
        if (rc == -4 || (cancel_token && *cancel_token)) {
            free(body);
            curl_free(encoded_q);
            return strdup("{\"error\":\"cancelled\",\"message\":\"The user cancelled this operation\"}");
        }
        if (rc == 0 && body && http_code == 200) {
            results_arr = pico_ws_mf_bing_html_parse(body, num_results);
            if (results_arr && csilk_json_array_size(results_arr) > 0) {
                source = "bing";
            }
        }
        free(body);
    }
    curl_free(encoded_q);

    /* 5. CJK-aware Wikipedia OpenSearch fallback */
    if (!results_arr || csilk_json_array_size(results_arr) == 0) {
        csilk_json_free(results_arr);
        results_arr = pico_ws_wikipedia_opensearch(query, num_results, cancel_token);
        if (cancel_token && *cancel_token) {
            csilk_json_free(results_arr);
            return strdup("{\"error\":\"cancelled\",\"message\":\"The user cancelled this operation\"}");
        }
        if (results_arr && csilk_json_array_size(results_arr) > 0) {
            source = "wikipedia";
        }
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "query", query);
    size_t count = results_arr ? csilk_json_array_size(results_arr) : 0;
    csilk_json_add_number(res, "count", (double)count);
    csilk_json_add_string(res, "source", source);
    csilk_json_add_bool(res, "cached", false);
    if (results_arr) {
        csilk_json_add_array(res, "results", results_arr);
    } else {
        csilk_json_add_array(res, "results", csilk_json_array());
    }

    size_t out_len = 0;
    char*  serialized = csilk_json_serialize(res, &out_len);
    if (use_cache && count > 0) {
        csilk_json_replace_object(res, "cached", csilk_json_bool(true));
        char* cached_ser = csilk_json_serialize(res, NULL);
        if (cached_ser) {
            pico_ws_cache_store(query, num_results, cached_ser);
            free(cached_ser);
        }
    }
    csilk_json_free(res);
    return serialized;
}

/* -------------------------------------------------------------------------- */
/* Tool execution entry: fetch_webpage                                                 */
/* -------------------------------------------------------------------------- */

static bool
url_prefers_direct_fetch(const char* url)
{
    if (!url || !url[0]) {
        return false;
    }
    const char* host = strstr(url, "://");
    host = host ? (host + 3) : url;
    if (strncasecmp(host, "raw.githubusercontent.com/", 26) == 0 ||
        strncasecmp(host, "api.github.com/", 15) == 0) {
        return true;
    }
    const char* path = strchr(host, '/');
    if (!path) {
        return false;
    }
    const char* end = path;
    while (*end && *end != '?' && *end != '#') {
        end++;
    }
    size_t plen = (size_t)(end - path);
    static const char* const k_exts[] = {
        ".json", ".txt", ".md", ".markdown", ".yaml", ".yml", ".toml", ".xml", ".csv",
        ".c",    ".h",   ".py", ".rs",       ".go",   ".ts",  ".js",
    };
    for (size_t i = 0; i < sizeof(k_exts) / sizeof(k_exts[0]); i++) {
        size_t elen = strlen(k_exts[i]);
        if (plen >= elen && strncasecmp(end - elen, k_exts[i], elen) == 0) {
            return true;
        }
    }
    return false;
}

static bool
content_type_is_html(const char* ct)
{
    if (!ct || !ct[0]) {
        return true;
    }
    if (strcasestr(ct, "html") != NULL || strcasestr(ct, "xhtml") != NULL) {
        return true;
    }
    return false;
}

static char*
exec_fetch_webpage(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    if (!args) {
        return strdup("{\"error\":\"invalid_parameters\",\"message\":\"missing url\"}");
    }

    const char* url = csilk_json_get_string(args, "url");
    if (!url || !url[0]) {
        return strdup("{\"error\":\"invalid_parameters\",\"message\":\"url must be non-empty\"}");
    }

    /* 1. SSRF block check */
    if (!mf_ai_rule_validate_url(url, 4096)) {
        return strdup("{\"error\":\"forbidden_url\",\"message\":\"Access to local or private "
                      "network addresses is prohibited for security.\"}");
    }

    size_t max_chars = 8000;
    double mc = db_get_num(args, "max_chars");
    if (mc >= 500.0 && mc <= 32000.0) {
        max_chars = (size_t)mc;
    } else if (mc > 32000.0) {
        max_chars = 32000;
    }
    bool raw = csilk_json_as_bool(csilk_json_get(args, "raw"), false);

    const volatile bool* cancel_token = ctx ? ctx->cancel_token : NULL;
    if (cancel_token && *cancel_token) {
        return strdup("{\"error\":\"cancelled\",\"message\":\"The user cancelled this operation\"}");
    }

    char*       content_text = NULL;
    char        extracted_title[512];
    char        content_type[128];
    const char* source = "direct";
    bool        preserve_raw = raw;
    extracted_title[0] = '\0';
    content_type[0] = '\0';

    const char* force_direct_env = getenv("PICO_AGENT_FETCH_DIRECT");
    bool        skip_jina = raw || url_prefers_direct_fetch(url) ||
                     (force_direct_env && strcmp(force_direct_env, "1") == 0);

    /* 2. Primary channel (HTML pages only, non-raw/direct mode): extract structured Markdown via Jina Reader */
    if (!skip_jina) {
        char   jina_url[4096 + 32];
        int    jlen = snprintf(jina_url, sizeof(jina_url), "https://r.jina.ai/%s", url);
        char*  jina_body = NULL;
        size_t jina_len = 0;
        long   jina_code = 0;
        char   jina_ct[128] = {0};
        int    rc = (jlen > 0 && (size_t)jlen < sizeof(jina_url))
                        ? mf_web_curl_http_get_ex(jina_url,
                                                  DEFAULT_FETCH_TIMEOUT_MS,
                                                  "text/plain",
                                                  NULL,
                                                  &jina_body,
                                                  &jina_len,
                                                  &jina_code,
                                                  jina_ct,
                                                  sizeof(jina_ct),
                                                  cancel_token)
                        : -1;

        if (rc == -4 || (cancel_token && *cancel_token)) {
            free(jina_body);
            return strdup("{\"error\":\"cancelled\",\"message\":\"The user cancelled this operation\"}");
        }
        if (rc == 0 && jina_body && jina_code == 200 && jina_len > 0) {
            source = "jina";
            if (jina_ct[0]) {
                snprintf(content_type, sizeof(content_type), "%s", jina_ct);
            }
            if (strncmp(jina_body, "Title: ", 7) == 0) {
                const char* nl = strchr(jina_body, '\n');
                if (nl) {
                    size_t tlen = (size_t)(nl - (jina_body + 7));
                    if (tlen >= sizeof(extracted_title)) {
                        tlen = sizeof(extracted_title) - 1;
                    }
                    memcpy(extracted_title, jina_body + 7, tlen);
                    extracted_title[tlen] = '\0';
                }
            }
            content_text = jina_body; /* Transfer ownership */
        } else {
            free(jina_body);
        }
    }

    /* 3. Direct / fallback channel: direct HTTP GET, distinguish plain text/JSON/Markdown vs HTML by Content-Type */
    if (!content_text) {
        char*  direct_body = NULL;
        size_t direct_len = 0;
        long   direct_code = 0;
        int    direct_rc = mf_web_curl_http_get_ex(url,
                                                DEFAULT_FETCH_TIMEOUT_MS,
                                                "text/markdown,text/plain,application/json,text/html;q=0.9,*/*;q=0.8",
                                                NULL,
                                                &direct_body,
                                                &direct_len,
                                                &direct_code,
                                                content_type,
                                                sizeof(content_type),
                                                cancel_token);

        if (direct_rc == -4 || (cancel_token && *cancel_token)) {
            free(direct_body);
            return strdup("{\"error\":\"cancelled\",\"message\":\"The user cancelled this operation\"}");
        }
        if (direct_rc == -2) {
            free(direct_body);
            return strdup("{\"error\":\"forbidden_redirect_url\",\"message\":\"Redirect to "
                          "internal subnet was blocked.\"}");
        }
        if (direct_rc != 0 || !direct_body || direct_code >= 400) {
            free(direct_body);
            const char* err_kind = (direct_rc == -3)
                                       ? "memory_error"
                                       : ((direct_rc != 0) ? "network_error" : "fetch_failed");
            csilk_json_t* err = csilk_json_object();
            csilk_json_add_string(err, "error", err_kind);
            csilk_json_add_number(err, "status_code", (double)direct_code);
            csilk_json_add_string(err, "url", url);
            size_t elen = 0;
            char*  estr = csilk_json_serialize(err, &elen);
            csilk_json_free(err);
            return estr;
        }

        source = "direct";
        if (!raw && content_type_is_html(content_type)) {
            const char* t_start = strstr(direct_body, "<title");
            if (t_start) {
                const char* inner = strchr(t_start, '>');
                if (inner) {
                    inner++;
                    const char* t_end = strstr(inner, "</title>");
                    if (t_end) {
                        size_t tlen = (size_t)(t_end - inner);
                        if (tlen >= sizeof(extracted_title)) {
                            tlen = sizeof(extracted_title) - 1;
                        }
                        memcpy(extracted_title, inner, tlen);
                        extracted_title[tlen] = '\0';
                        char* utitle = mf_web_html_unescape_entities(extracted_title);
                        strncpy(extracted_title, utitle, sizeof(extracted_title) - 1);
                        extracted_title[sizeof(extracted_title) - 1] = '\0';
                        free(utitle);
                    }
                }
            }
            content_text = mf_web_html_strip_tags(direct_body);
            free(direct_body);
        } else {
            preserve_raw = true;
            content_text = direct_body; /* Preserve JSON/Markdown/plain-text intact */
        }
    }

    if (!content_text) {
        content_text = strdup("");
    } else if (!preserve_raw) {
        char* cleaned = ai_strip_markdown_images(content_text);
        if (cleaned) {
            free(content_text);
            content_text = cleaned;
        }
    }

    /* 4. Token-budget-safe truncation (aligned to UTF-8 character boundary) */
    bool   truncated = false;
    size_t clen = strlen(content_text);
    if (clen > max_chars) {
        mf_utf8_truncate(content_text, max_chars);
        truncated = true;
        const char* banner = "\n\n[Content truncated due to character limit]";
        size_t      cur_len = strlen(content_text);
        char*       expanded = (char*)realloc(content_text, cur_len + strlen(banner) + 1);
        if (expanded) {
            content_text = expanded;
            strcat(content_text, banner);
        }
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "url", url);
    csilk_json_add_string(res, "title", extracted_title);
    csilk_json_add_string(res, "source", source);
    if (content_type[0]) {
        csilk_json_add_string(res, "content_type", content_type);
    }
    csilk_json_add_string(res, "content", content_text);
    csilk_json_add_bool(res, "truncated", truncated);

    free(content_text);
    size_t out_len = 0;
    char*  serialized = csilk_json_serialize(res, &out_len);
    csilk_json_free(res);
    return serialized;
}

/* -------------------------------------------------------------------------- */
/* Tool registration                                                                   */
/* -------------------------------------------------------------------------- */

static const ai_tool_spec_t s_web_search_tool_specs[] = {
    {
     .name = "web_search",
     .description = "Search the web for current documentation, technical facts, news, or general information, returning titles, URLs, and snippets.",
     .permission = AI_PERM_READ,
     .risk = AI_RISK_LOW,
     .execute = exec_web_search,
     .param_count = 2,
     .params =
            {
                AI_TOOL_PARAM_REQ(
                    "query",
                    "string",
                    "Search query or keywords, e.g. 'OpenAI Responses API documentation' or 'Linux Landlock ABI v4'"),
                AI_TOOL_PARAM("num_results", "integer", "Number of results to return (default 5, range 1-10)"),
            }, },
    {
     .name = "fetch_webpage",
     .description = "Fetch and read the main content of a webpage or raw text/JSON/Markdown URL (SSRF-protected). Use after web_search when snippets are insufficient, or to inspect documentation URLs directly.",
     .permission = AI_PERM_READ,
     .risk = AI_RISK_LOW,
     .execute = exec_fetch_webpage,
     .param_count = 3,
     .params =
            {
                AI_TOOL_PARAM_REQ(
                    "url",
                    "string",
                    "Target HTTP or HTTPS URL to fetch"),
                AI_TOOL_PARAM("max_chars",
                              "integer",
                              "Maximum content characters to return (default 8000, range 500-32000)"),
                AI_TOOL_PARAM("raw",
                              "boolean",
                              "If true, fetch directly without reader proxy and preserve raw plain-text/JSON/Markdown content"),
            }, },
};

void
ai_tool_web_search_register_all(void)
{
    ai_tool_register_specs(s_web_search_tool_specs,
                           sizeof(s_web_search_tool_specs) / sizeof(s_web_search_tool_specs[0]));
}
