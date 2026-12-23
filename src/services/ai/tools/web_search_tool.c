#include "services/ai/tools/web_search_internal.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int
base64_val(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+' || c == '-') {
        return 62;
    }
    if (c == '/' || c == '_') {
        return 63;
    }
    return -1;
}

/**
 * @brief Decode the real target URL from Bing /ck/a?u=a1<base64> form
 */
char*
mf_bing_unpack_url(const char* href)
{
    if (!href || !href[0]) {
        return strdup("");
    }
    const char* p = strstr(href, "u=a1");
    if (!p) {
        p = strstr(href, "/ck/a?");
    }
    if (!p) {
        return strdup(href);
    }
    const char* u_start = strstr(href, "u=a1");
    if (!u_start) {
        return strdup(href);
    }
    u_start += 4; /* Skip u=a1 */

    const char* u_end = u_start;
    while (*u_end && *u_end != '&' && *u_end != '#') {
        u_end++;
    }
    size_t in_len = (size_t)(u_end - u_start);
    if (in_len == 0 || in_len > 4096) {
        return strdup(href);
    }

    char* decoded = (char*)malloc(in_len + 1);
    if (!decoded) {
        return strdup(href);
    }

    size_t   di = 0;
    uint32_t buf = 0;
    int      bits = 0;
    for (size_t i = 0; i < in_len; i++) {
        char c = u_start[i];
        if (c == '=') {
            break;
        }
        int val = base64_val(c);
        if (val < 0) {
            continue;
        }
        buf = (buf << 6) | val;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            decoded[di++] = (char)((buf >> bits) & 0xFF);
        }
    }
    decoded[di] = '\0';

    if (strncmp(decoded, "http://", 7) == 0 || strncmp(decoded, "https://", 8) == 0) {
        return decoded;
    }

    free(decoded);
    return strdup(href);
}

/* -------------------------------------------------------------------------- */
/* Bing search results HTML parser                                                   */
/* -------------------------------------------------------------------------- */

csilk_json_t*
mf_bing_html_parse(const char* html, size_t max_results)
{
    csilk_json_t* list = csilk_json_array();
    if (!html || !html[0]) {
        return list;
    }

    const char* cur = html;
    size_t      count = 0;

    while (count < max_results) {
        const char* li = strstr(cur, "<li class=\"b_algo\"");
        if (!li) {
            break;
        }
        const char* next_li = strstr(li + 18, "<li class=\"b_algo\"");
        cur = next_li ? next_li : (li + strlen(li));

        /* Extract <h2><a ... href="URL">Title</a></h2> */
        const char* h2 = strstr(li, "<h2");
        if (!h2 || (next_li && h2 > next_li)) {
            continue;
        }
        const char* a = strstr(h2, "<a ");
        if (!a || (next_li && a > next_li)) {
            continue;
        }
        const char* href_attr = strstr(a, "href=\"");
        if (!href_attr || (next_li && href_attr > next_li)) {
            continue;
        }
        href_attr += 6;
        const char* href_end = strchr(href_attr, '"');
        if (!href_end) {
            continue;
        }

        char   raw_href[2048];
        size_t hlen = (size_t)(href_end - href_attr);
        if (hlen >= sizeof(raw_href)) {
            hlen = sizeof(raw_href) - 1;
        }
        memcpy(raw_href, href_attr, hlen);
        raw_href[hlen] = '\0';

        char* canonical_url = mf_bing_unpack_url(raw_href);

        /* Extract title */
        const char* a_content_start = strchr(a, '>');
        if (!a_content_start) {
            free(canonical_url);
            continue;
        }
        a_content_start++;
        const char* a_content_end = strstr(a_content_start, "</a>");
        if (!a_content_end) {
            free(canonical_url);
            continue;
        }

        char   raw_title[1024];
        size_t tlen = (size_t)(a_content_end - a_content_start);
        if (tlen >= sizeof(raw_title)) {
            tlen = sizeof(raw_title) - 1;
        }
        memcpy(raw_title, a_content_start, tlen);
        raw_title[tlen] = '\0';

        char* clean_title = mf_web_html_strip_tags(raw_title);

        /* Extract snippet: match <div class="b_caption"><p ...> or <p class="b_lineclamp */
        char raw_snippet[2048];
        raw_snippet[0] = '\0';
        const char* cap = strstr(h2, "class=\"b_caption\"");
        if (!cap || (next_li && cap > next_li)) {
            cap = strstr(h2, "class=\"b_lineclamp");
        }
        if (cap && (!next_li || cap < next_li)) {
            const char* p_start = strchr(cap, '>');
            if (p_start) {
                p_start++;
                /* If there is an inner <p>, look for the inner one */
                const char* inner_p = strstr(cap, "<p");
                if (inner_p && (!next_li || inner_p < next_li)) {
                    const char* inner_p_start = strchr(inner_p, '>');
                    if (inner_p_start) {
                        p_start = inner_p_start + 1;
                    }
                }
                const char* p_end = strstr(p_start, "</p>");
                if (p_end && (!next_li || p_end < next_li)) {
                    size_t slen = (size_t)(p_end - p_start);
                    if (slen >= sizeof(raw_snippet)) {
                        slen = sizeof(raw_snippet) - 1;
                    }
                    memcpy(raw_snippet, p_start, slen);
                    raw_snippet[slen] = '\0';
                }
            }
        }

        char* clean_snippet = mf_web_html_strip_tags(raw_snippet);

        /* Filter out invalid items */
        if (clean_title[0] && canonical_url[0]) {
            csilk_json_t* item = csilk_json_object();
            csilk_json_add_string(item, "title", clean_title);
            csilk_json_add_string(item, "url", canonical_url);
            csilk_json_add_string(item, "snippet", clean_snippet);
            csilk_json_array_append(list, item);
            count++;
        }

        free(canonical_url);
        free(clean_title);
        free(clean_snippet);
    }

    return list;
}

/* -------------------------------------------------------------------------- */
/* DuckDuckGo HTML search results parser                                              */
/* -------------------------------------------------------------------------- */

static int
hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static char*
percent_decode_slice(const char* src, size_t len)
{
    char* out = (char*)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    size_t di = 0;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '%' && i + 2 < len) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out[di++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        } else if (src[i] == '+') {
            out[di++] = ' ';
            continue;
        }
        out[di++] = src[i];
    }
    out[di] = '\0';
    return out;
}

char*
mf_ddg_unpack_url(const char* href)
{
    if (!href || !href[0]) {
        return strdup("");
    }
    const char* uddg = strstr(href, "uddg=");
    if (uddg) {
        uddg += 5;
        const char* end = uddg;
        while (*end && *end != '&' && *end != '#') {
            end++;
        }
        size_t slen = (size_t)(end - uddg);
        if (slen > 0 && slen <= 4096) {
            char* decoded = percent_decode_slice(uddg, slen);
            if (decoded && (strncmp(decoded, "http://", 7) == 0 ||
                            strncmp(decoded, "https://", 8) == 0)) {
                return decoded;
            }
            free(decoded);
        }
    }
    if (strncmp(href, "http://", 7) == 0 || strncmp(href, "https://", 8) == 0) {
        return strdup(href);
    }
    if (strncmp(href, "//", 2) == 0) {
        size_t hlen = strlen(href);
        char*  full = (char*)malloc(hlen + 7);
        if (full) {
            snprintf(full, hlen + 7, "https:%s", href);
            return full;
        }
    }
    return strdup(href);
}

static bool
ddg_extract_attr_href(const char* tag_start, const char* tag_end, char* out, size_t cap)
{
    out[0] = '\0';
    const char* h = strstr(tag_start, "href=\"");
    char        q = '"';
    if (!h || h >= tag_end) {
        h = strstr(tag_start, "href='");
        q = '\'';
    }
    if (!h || h >= tag_end) {
        return false;
    }
    h += 6;
    const char* he = memchr(h, q, (size_t)(tag_end - h));
    if (!he) {
        return false;
    }
    size_t len = (size_t)(he - h);
    if (len >= cap) {
        len = cap - 1;
    }
    memcpy(out, h, len);
    out[len] = '\0';
    return len > 0;
}

csilk_json_t*
mf_ddg_html_parse(const char* html, size_t max_results)
{
    csilk_json_t* list = csilk_json_array();
    if (!html || !html[0] || max_results == 0) {
        return list;
    }

    const char* cur = html;
    size_t      count = 0;

    while (count < max_results) {
        const char* cls = strstr(cur, "result__a");
        if (!cls) {
            break;
        }
        /* Walk back to the enclosing <a tag */
        const char* a = cls;
        while (a > html && *a != '<') {
            a--;
        }
        if (strncasecmp(a, "<a", 2) != 0 ||
            (a[2] != ' ' && a[2] != '\t' && a[2] != '\r' && a[2] != '\n')) {
            cur = cls + 9;
            continue;
        }
        const char* a_end_tag = strchr(a, '>');
        if (!a_end_tag) {
            break;
        }
        const char* next_cls = strstr(cls + 9, "result__a");
        const char* next_a = next_cls;
        if (next_a) {
            while (next_a > a_end_tag && *next_a != '<') {
                next_a--;
            }
        }
        const char* seg_end = (next_a && next_a > a_end_tag) ? next_a : (a + strlen(a));
        cur = next_cls ? next_cls : seg_end;

        char raw_href[2048];
        if (!ddg_extract_attr_href(a, a_end_tag + 1, raw_href, sizeof(raw_href))) {
            continue;
        }
        char* unescaped_href = mf_web_html_unescape_entities(raw_href);
        char* canonical_url = mf_ddg_unpack_url(unescaped_href);
        free(unescaped_href);

        const char* t_start = a_end_tag + 1;
        const char* t_end = strstr(t_start, "</a>");
        if (!t_end || t_end > seg_end) {
            free(canonical_url);
            continue;
        }
        char   raw_title[1024];
        size_t tlen = (size_t)(t_end - t_start);
        if (tlen >= sizeof(raw_title)) {
            tlen = sizeof(raw_title) - 1;
        }
        memcpy(raw_title, t_start, tlen);
        raw_title[tlen] = '\0';
        char* clean_title = mf_web_html_strip_tags(raw_title);

        char        raw_snippet[2048];
        raw_snippet[0] = '\0';
        const char* sn = strstr(t_end + 4, "result__snippet");
        if (sn && sn < seg_end) {
            const char* sn_start = strchr(sn, '>');
            if (sn_start && sn_start < seg_end) {
                sn_start++;
                const char* sn_end_a = strstr(sn_start, "</a>");
                const char* sn_end_d = strstr(sn_start, "</div>");
                const char* sn_end_s = strstr(sn_start, "</span>");
                const char* sn_end = NULL;
                if (sn_end_a && sn_end_a < seg_end) {
                    sn_end = sn_end_a;
                }
                if (sn_end_d && sn_end_d < seg_end && (!sn_end || sn_end_d < sn_end)) {
                    sn_end = sn_end_d;
                }
                if (sn_end_s && sn_end_s < seg_end && (!sn_end || sn_end_s < sn_end)) {
                    sn_end = sn_end_s;
                }
                if (sn_end && sn_end > sn_start) {
                    size_t slen = (size_t)(sn_end - sn_start);
                    if (slen >= sizeof(raw_snippet)) {
                        slen = sizeof(raw_snippet) - 1;
                    }
                    memcpy(raw_snippet, sn_start, slen);
                    raw_snippet[slen] = '\0';
                }
            }
        }
        char* clean_snippet = mf_web_html_strip_tags(raw_snippet);

        if (clean_title[0] && canonical_url && canonical_url[0] &&
            (strncmp(canonical_url, "http://", 7) == 0 ||
             strncmp(canonical_url, "https://", 8) == 0)) {
            csilk_json_t* item = csilk_json_object();
            csilk_json_add_string(item, "title", clean_title);
            csilk_json_add_string(item, "url", canonical_url);
            csilk_json_add_string(item, "snippet", clean_snippet);
            csilk_json_array_append(list, item);
            count++;
        }

        free(canonical_url);
        free(clean_title);
        free(clean_snippet);
    }

    return list;
}

/* -------------------------------------------------------------------------- */
/* Wikipedia OpenSearch fallback                                                 */
/* -------------------------------------------------------------------------- */

static bool
query_has_cjk(const char* s)
{
    if (!s) {
        return false;
    }
    const unsigned char* p = (const unsigned char*)s;
    while (*p) {
        if (*p >= 0xE3 && *p <= 0xE9 && p[1] && p[2]) {
            return true;
        }
        p++;
    }
    return false;
}

static csilk_json_t*
wikipedia_opensearch_lang(const char*          lang,
                          const char*          query,
                          size_t               max_results,
                          const volatile bool* cancel_token)
{
    csilk_json_t* list = csilk_json_array();
    if (!lang || !lang[0] || !query || !query[0]) {
        return list;
    }
    if (cancel_token && *cancel_token) {
        return list;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        return list;
    }
    char* encoded_q = curl_easy_escape(curl, query, (int)strlen(query));
    curl_easy_cleanup(curl);
    if (!encoded_q) {
        return list;
    }

    char url[1024];
    int  ulen = snprintf(url,
                         sizeof(url),
                         "https://%s.wikipedia.org/w/api.php?action=opensearch&search=%s&limit=%zu&"
                         "namespace=0&format=json",
                         lang,
                         encoded_q,
                         max_results);
    curl_free(encoded_q);
    if (ulen <= 0 || (size_t)ulen >= sizeof(url)) {
        return list;
    }

    char*  body = NULL;
    size_t body_len = 0;
    long   http_code = 0;
    int    rc = mf_web_curl_http_get(
        url, DEFAULT_SEARCH_TIMEOUT_MS, "application/json", &body, &body_len, &http_code, cancel_token);
    if (rc != 0 || !body || http_code != 200) {
        free(body);
        return list;
    }

    csilk_json_t* root = csilk_json_parse(body);
    free(body);
    if (!root || !csilk_json_is_array(root)) {
        if (root) {
            csilk_json_free(root);
        }
        return list;
    }

    /* Format: [query, [titles], [snippets], [urls]] */
    if (csilk_json_array_size(root) >= 4) {
        const csilk_json_t* titles = csilk_json_array_get(root, 1);
        const csilk_json_t* snippets = csilk_json_array_get(root, 2);
        const csilk_json_t* urls = csilk_json_array_get(root, 3);

        if (titles && urls && csilk_json_is_array(titles) && csilk_json_is_array(urls)) {
            size_t n = csilk_json_array_size(titles);
            size_t un = csilk_json_array_size(urls);
            size_t sn = (snippets && csilk_json_is_array(snippets)) ? csilk_json_array_size(snippets) : 0;
            for (size_t i = 0; i < n && i < un && i < max_results; i++) {
                const char* t = csilk_json_string_value(csilk_json_array_get(titles, i));
                const char* s =
                    (i < sn) ? csilk_json_string_value(csilk_json_array_get(snippets, i)) : "";
                const char* u = csilk_json_string_value(csilk_json_array_get(urls, i));
                if (t && t[0] && u && u[0]) {
                    csilk_json_t* item = csilk_json_object();
                    csilk_json_add_string(item, "title", t);
                    csilk_json_add_string(item, "url", u);
                    csilk_json_add_string(item, "snippet", s ? s : "");
                    csilk_json_array_append(list, item);
                }
            }
        }
    }

    csilk_json_free(root);
    return list;
}

static csilk_json_t*
wikipedia_opensearch(const char* query, size_t max_results, const volatile bool* cancel_token)
{
    const char* primary = query_has_cjk(query) ? "zh" : "en";
    const char* secondary = query_has_cjk(query) ? "en" : "zh";
    csilk_json_t* list = wikipedia_opensearch_lang(primary, query, max_results, cancel_token);
    if ((!list || csilk_json_array_size(list) == 0) && !(cancel_token && *cancel_token)) {
        csilk_json_free(list);
        list = wikipedia_opensearch_lang(secondary, query, max_results, cancel_token);
    }
    return list;
}

/* -------------------------------------------------------------------------- */
/* Tool execution entry: web_search                                                    */
/* -------------------------------------------------------------------------- */

static pthread_mutex_t s_ws_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static char            s_ws_mode[16] = "live";

#define WS_CACHE_MAX_ENTRIES 32
#define WS_CACHE_TTL_SEC     900 /* 15 minutes */

typedef struct {
    bool    used;
    char    key[512];
    int64_t stored_at;
    char*   json_result;
} ws_cache_entry_t;

static ws_cache_entry_t s_ws_cache[WS_CACHE_MAX_ENTRIES];

void
ai_web_search_set_mode(const char* mode)
{
    pthread_mutex_lock(&s_ws_cache_lock);
    if (!mode || !mode[0] || strcasecmp(mode, "live") == 0) {
        snprintf(s_ws_mode, sizeof(s_ws_mode), "live");
    } else if (strcasecmp(mode, "cached") == 0) {
        snprintf(s_ws_mode, sizeof(s_ws_mode), "cached");
    } else if (strcasecmp(mode, "disabled") == 0) {
        snprintf(s_ws_mode, sizeof(s_ws_mode), "disabled");
    }
    pthread_mutex_unlock(&s_ws_cache_lock);
}

const char*
ai_web_search_get_mode(void)
{
    pthread_mutex_lock(&s_ws_cache_lock);
    const char* m = s_ws_mode;
    pthread_mutex_unlock(&s_ws_cache_lock);
    return m;
}

void
ai_web_search_clear_cache(void)
{
    pthread_mutex_lock(&s_ws_cache_lock);
    for (int i = 0; i < WS_CACHE_MAX_ENTRIES; i++) {
        free(s_ws_cache[i].json_result);
        memset(&s_ws_cache[i], 0, sizeof(s_ws_cache[i]));
    }
    pthread_mutex_unlock(&s_ws_cache_lock);
}

static void
ws_cache_make_key(const char* query, size_t num_results, char* out, size_t cap)
{
    snprintf(out, cap, "%zu:%s", num_results, query ? query : "");
}

static char*
ws_cache_lookup(const char* query, size_t num_results)
{
    char    key[512];
    ws_cache_make_key(query, num_results, key, sizeof(key));
    int64_t now = (int64_t)time(NULL);
    char*   hit = NULL;
    pthread_mutex_lock(&s_ws_cache_lock);
    for (int i = 0; i < WS_CACHE_MAX_ENTRIES; i++) {
        if (!s_ws_cache[i].used) {
            continue;
        }
        if (now - s_ws_cache[i].stored_at > WS_CACHE_TTL_SEC) {
            free(s_ws_cache[i].json_result);
            memset(&s_ws_cache[i], 0, sizeof(s_ws_cache[i]));
            continue;
        }
        if (strcmp(s_ws_cache[i].key, key) == 0 && s_ws_cache[i].json_result) {
            hit = strdup(s_ws_cache[i].json_result);
            break;
        }
    }
    pthread_mutex_unlock(&s_ws_cache_lock);
    return hit;
}

static void
ws_cache_store(const char* query, size_t num_results, const char* json_result)
{
    if (!query || !query[0] || !json_result || !json_result[0]) {
        return;
    }
    char key[512];
    ws_cache_make_key(query, num_results, key, sizeof(key));
    int64_t now = (int64_t)time(NULL);
    pthread_mutex_lock(&s_ws_cache_lock);
    int slot = -1;
    int oldest = 0;
    for (int i = 0; i < WS_CACHE_MAX_ENTRIES; i++) {
        if (s_ws_cache[i].used && strcmp(s_ws_cache[i].key, key) == 0) {
            slot = i;
            break;
        }
        if (!s_ws_cache[i].used && slot < 0) {
            slot = i;
        }
        if (s_ws_cache[i].stored_at < s_ws_cache[oldest].stored_at) {
            oldest = i;
        }
    }
    if (slot < 0) {
        slot = oldest;
    }
    free(s_ws_cache[slot].json_result);
    s_ws_cache[slot].used = true;
    snprintf(s_ws_cache[slot].key, sizeof(s_ws_cache[slot].key), "%s", key);
    s_ws_cache[slot].stored_at = now;
    s_ws_cache[slot].json_result = strdup(json_result);
    pthread_mutex_unlock(&s_ws_cache_lock);
}

int
ai_web_search_cache_put_for_test(const char* query, size_t num_results, const char* json_result)
{
    ws_cache_store(query, num_results, json_result);
    return 0;
}

char*
ai_web_search_cache_get_for_test(const char* query, size_t num_results)
{
    return ws_cache_lookup(query, num_results);
}

static csilk_json_t*
search_via_searxng(const char* base_url,
                   const char* encoded_q,
                   size_t      num_results,
                   const volatile bool* cancel_token)
{
    if (!base_url || !base_url[0] || !encoded_q) {
        return NULL;
    }
    char url[2048];
    const char* sep = strchr(base_url, '?') ? "&" : "?";
    if (snprintf(url, sizeof(url), "%s%sq=%s&format=json", base_url, sep, encoded_q) >=
        (int)sizeof(url)) {
        return NULL;
    }
    char*  body = NULL;
    size_t body_len = 0;
    long   http_code = 0;
    if (mf_web_curl_http_get(url,
                             DEFAULT_SEARCH_TIMEOUT_MS,
                             "application/json",
                             &body,
                             &body_len,
                             &http_code,
                             cancel_token) != 0 ||
        !body || http_code != 200) {
        free(body);
        return NULL;
    }
    csilk_json_t* doc = csilk_json_parse(body);
    free(body);
    const csilk_json_t* arr = doc ? csilk_json_get_array(doc, "results") : NULL;
    if (!arr || !csilk_json_is_array(arr)) {
        csilk_json_free(doc);
        return NULL;
    }
    csilk_json_t* out = csilk_json_array();
    size_t        n = csilk_json_array_size(arr);
    for (size_t i = 0; i < n && csilk_json_array_size(out) < num_results; i++) {
        const csilk_json_t* it = csilk_json_array_get(arr, i);
        const char* title = it ? csilk_json_get_string(it, "title") : NULL;
        const char* u = it ? csilk_json_get_string(it, "url") : NULL;
        const char* sn = it ? csilk_json_get_string(it, "content") : NULL;
        if (title && u && u[0]) {
            csilk_json_t* r = csilk_json_object();
            csilk_json_add_string(r, "title", title);
            csilk_json_add_string(r, "url", u);
            csilk_json_add_string(r, "snippet", sn ? sn : "");
            csilk_json_array_append(out, r);
        }
    }
    csilk_json_free(doc);
    return out;
}

static csilk_json_t*
search_via_brave(const char*          api_key,
                 const char*          encoded_q,
                 size_t               num_results,
                 const volatile bool* cancel_token)
{
    if (!api_key || !api_key[0] || !encoded_q) {
        return NULL;
    }
    char url[2048];
    if (snprintf(url,
                 sizeof(url),
                 "https://api.search.brave.com/res/v1/web/search?q=%s&count=%zu",
                 encoded_q,
                 num_results) >= (int)sizeof(url)) {
        return NULL;
    }
    char hdr[512];
    if (snprintf(hdr, sizeof(hdr), "X-Subscription-Token: %s", api_key) >= (int)sizeof(hdr)) {
        return NULL;
    }
    char*  body = NULL;
    size_t body_len = 0;
    long   http_code = 0;
    if (mf_web_curl_http_get_ex(url,
                                DEFAULT_SEARCH_TIMEOUT_MS,
                                "application/json",
                                hdr,
                                &body,
                                &body_len,
                                &http_code,
                                NULL,
                                0,
                                cancel_token) != 0 ||
        !body || http_code != 200) {
        free(body);
        return NULL;
    }
    csilk_json_t*       doc = csilk_json_parse(body);
    free(body);
    const csilk_json_t* web = doc ? csilk_json_get_object(doc, "web") : NULL;
    const csilk_json_t* arr = web ? csilk_json_get_array(web, "results") : NULL;
    if (!arr || !csilk_json_is_array(arr)) {
        csilk_json_free(doc);
        return NULL;
    }
    csilk_json_t* out = csilk_json_array();
    size_t        n = csilk_json_array_size(arr);
    for (size_t i = 0; i < n && csilk_json_array_size(out) < num_results; i++) {
        const csilk_json_t* it = csilk_json_array_get(arr, i);
        const char*         title = it ? csilk_json_get_string(it, "title") : NULL;
        const char*         u = it ? csilk_json_get_string(it, "url") : NULL;
        const char*         sn = it ? csilk_json_get_string(it, "description") : NULL;
        if (title && u && u[0]) {
            csilk_json_t* r = csilk_json_object();
            csilk_json_add_string(r, "title", title);
            csilk_json_add_string(r, "url", u);
            csilk_json_add_string(r, "snippet", sn ? sn : "");
            csilk_json_array_append(out, r);
        }
    }
    csilk_json_free(doc);
    return out;
}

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
    pthread_mutex_lock(&s_ws_cache_lock);
    snprintf(cur_mode, sizeof(cur_mode), "%s", s_ws_mode);
    pthread_mutex_unlock(&s_ws_cache_lock);
    if (strcmp(cur_mode, "disabled") == 0) {
        return strdup("{\"error\":\"web_search_disabled\",\"message\":\"web_search is disabled by configuration\"}");
    }
    bool use_cache = (strcmp(cur_mode, "cached") == 0);
    if (use_cache) {
        char* hit = ws_cache_lookup(query, num_results);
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
        results_arr = search_via_searxng(searx_url, encoded_q, num_results, cancel_token);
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
            results_arr = search_via_brave(brave_key, encoded_q, num_results, cancel_token);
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
                results_arr = mf_ddg_html_parse(body, num_results);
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
            results_arr = mf_bing_html_parse(body, num_results);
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
        results_arr = wikipedia_opensearch(query, num_results, cancel_token);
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
            ws_cache_store(query, num_results, cached_ser);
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
