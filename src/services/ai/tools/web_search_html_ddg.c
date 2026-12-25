#include "services/ai/tools/web_search_internal.h"
#include <curl/curl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* -------------------------------------------------------------------------- */
/* DuckDuckGo HTML search results parser                                              */
/* -------------------------------------------------------------------------- */

static int
pico_ws_hex_val(char c)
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
pico_ws_percent_decode_slice(const char* src, size_t len)
{
    char* out = (char*)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    size_t di = 0;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '%' && i + 2 < len) {
            int hi = pico_ws_hex_val(src[i + 1]);
            int lo = pico_ws_hex_val(src[i + 2]);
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
pico_ws_mf_ddg_unpack_url(const char* href)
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
            char* decoded = pico_ws_percent_decode_slice(uddg, slen);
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
pico_ws_ddg_extract_attr_href(const char* tag_start, const char* tag_end, char* out, size_t cap)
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
pico_ws_mf_ddg_html_parse(const char* html, size_t max_results)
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
        if (!pico_ws_ddg_extract_attr_href(a, a_end_tag + 1, raw_href, sizeof(raw_href))) {
            continue;
        }
        char* unescaped_href = mf_web_html_unescape_entities(raw_href);
        char* canonical_url = pico_ws_mf_ddg_unpack_url(unescaped_href);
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
pico_ws_query_has_cjk(const char* s)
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
pico_ws_wikipedia_opensearch_lang(const char*          lang,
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

csilk_json_t*
pico_ws_wikipedia_opensearch(const char* query, size_t max_results, const volatile bool* cancel_token)
{
    const char* primary = pico_ws_query_has_cjk(query) ? "zh" : "en";
    const char* secondary = pico_ws_query_has_cjk(query) ? "en" : "zh";
    csilk_json_t* list = pico_ws_wikipedia_opensearch_lang(primary, query, max_results, cancel_token);
    if ((!list || csilk_json_array_size(list) == 0) && !(cancel_token && *cancel_token)) {
        csilk_json_free(list);
        list = pico_ws_wikipedia_opensearch_lang(secondary, query, max_results, cancel_token);
    }
    return list;
}
