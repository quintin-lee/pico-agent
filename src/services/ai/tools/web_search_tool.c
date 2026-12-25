#include "services/ai/tools/web_search_internal.h"
#include "services/ai/tools/web_search_tool_priv.h"
#include "services/ai/tools/tool_spec.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/web_search_tool.h"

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
/* Tool registration                                                                   */
/* -------------------------------------------------------------------------- */

static const ai_tool_spec_t s_web_search_tool_specs[] = {
    {
     .name = "web_search",
     .description = "Search the web for docs, facts, or news; returns titles, URLs, snippets.",
     .permission = AI_PERM_READ,
     .risk = AI_RISK_LOW,
     .execute = exec_web_search,
     .param_count = 2,
     .params =
            {
                AI_TOOL_PARAM_REQ(
                    "query",
                    "string",
                    "Search query"),
                AI_TOOL_PARAM("num_results", "integer", "Result count (1-10, default 5)"),
            }, },
    {
     .name = "fetch_webpage",
     .description = "Fetch a webpage or raw text/JSON/Markdown URL (SSRF-protected).",
     .permission = AI_PERM_READ,
     .risk = AI_RISK_LOW,
     .execute = web_search_tool_priv_exec_fetch_webpage,
     .param_count = 3,
     .params =
            {
                AI_TOOL_PARAM_REQ(
                    "url",
                    "string",
                    "HTTP/HTTPS URL"),
                AI_TOOL_PARAM("max_chars",
                              "integer",
                              "Max chars (500-32000, default 8000)"),
                AI_TOOL_PARAM("raw",
                              "boolean",
                              "Fetch raw content without reader proxy"),
            }, },
};

void
ai_tool_web_search_register_all(void)
{
    ai_tool_register_specs(s_web_search_tool_specs,
                           sizeof(s_web_search_tool_specs) / sizeof(s_web_search_tool_specs[0]));
}
