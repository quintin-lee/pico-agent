#pragma once
#include "services/ai/tools/registry.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Configure web search mode ("live" | "cached" | "disabled") and cache helpers.
 */
void ai_web_search_set_mode(const char* mode);
const char* ai_web_search_get_mode(void);
void ai_web_search_clear_cache(void);
int  ai_web_search_cache_put_for_test(const char* query, size_t num_results, const char* json_result);
char* ai_web_search_cache_get_for_test(const char* query, size_t num_results);

/**
 * @brief Register web_search and fetch_webpage tools
 */
void ai_tool_web_search_register_all(void);

/**
 * @brief Decode a Bing click-tracking URL (/ck/a?u=a1<base64>) to restore the original target link
 */
char* pico_ws_mf_bing_unpack_url(const char* href);

/**
 * @brief Parse Bing SERP HTML and return an entry list
 */
csilk_json_t* pico_ws_mf_bing_html_parse(const char* html, size_t max_results);

/**
 * @brief Decode a DuckDuckGo redirect tracking URL (//duckduckgo.com/l/?uddg=<url-encoded>)
 */
char* pico_ws_mf_ddg_unpack_url(const char* href);

/**
 * @brief Parse DuckDuckGo HTML search results and return an entry list
 */
csilk_json_t* pico_ws_mf_ddg_html_parse(const char* html, size_t max_results);

/**
 * @brief Normalize a Bing redirect URL, fixing the missing /search route and query params
 */
void mf_bing_normalize_redirect_url(char* target_url, size_t cap);

/**
 * @brief Safely truncate a UTF-8 string without cutting multibyte character boundaries
 * @return truncated valid byte length
 */
size_t mf_utf8_truncate(char* str, size_t max_bytes);

#ifdef __cplusplus
}
#endif
