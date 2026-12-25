#pragma once

#include "services/ai/tools/web_search_tool.h"
#include "services/ai/tools/tool_spec.h"
#include "services/ai/runtime/loop.h"
#include "domain/ai/rules.h"
#include "common/db.h"
#include "common/http_safety.h"
#include <stdbool.h>
#include <stddef.h>

#define DEFAULT_SEARCH_TIMEOUT_MS 8000L
#define DEFAULT_FETCH_TIMEOUT_MS 10000L

int mf_web_curl_http_get_ex(const char*          initial_url,
                            long                 timeout_ms,
                            const char*          accept_header,
                            const char*          extra_header,
                            char**               out_body,
                            size_t*              out_len,
                            long*                out_http_code,
                            char*                out_content_type,
                            size_t               content_type_cap,
                            const volatile bool* cancel_token);

int mf_web_curl_http_get(const char*          initial_url,
                         long                 timeout_ms,
                         const char*          accept_header,
                         char**               out_body,
                         size_t*              out_len,
                         long*                out_http_code,
                         const volatile bool* cancel_token);

char* mf_web_html_unescape_entities(const char* src);
char* mf_web_html_strip_tags(const char* html);

/* web_search_html.c */
char*        pico_ws_mf_bing_unpack_url(const char* href);
csilk_json_t* pico_ws_mf_bing_html_parse(const char* html, size_t max_results);
char*        pico_ws_mf_ddg_unpack_url(const char* href);
csilk_json_t* pico_ws_mf_ddg_html_parse(const char* html, size_t max_results);
csilk_json_t* pico_ws_wikipedia_opensearch(const char* query, size_t max_results, const volatile bool* cancel_token);

/* web_search_cache.c */
void          pico_ws_cache_store(const char* query, size_t num_results, const char* json_result);
char*         pico_ws_cache_lookup(const char* query, size_t num_results);
csilk_json_t* pico_ws_search_via_searxng(const char* base_url, const char* encoded_query,
                                         size_t num_results, const volatile bool* cancel_token);
csilk_json_t* pico_ws_search_via_brave(const char* api_key, const char* encoded_query,
                                       size_t num_results, const volatile bool* cancel_token);
extern pthread_mutex_t pico_ws_cache_lock;
const char*            ai_web_search_get_mode(void);
