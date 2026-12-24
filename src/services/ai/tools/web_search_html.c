#include "services/ai/tools/web_search_internal.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static int
pico_ws_base64_val(char c)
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
pico_ws_mf_bing_unpack_url(const char* href)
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
        int val = pico_ws_base64_val(c);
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
pico_ws_mf_bing_html_parse(const char* html, size_t max_results)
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

        char* canonical_url = pico_ws_mf_bing_unpack_url(raw_href);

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

/* -------------------------------------------------------------------------- */
/* Tool execution entry: web_search                                                    */
/* -------------------------------------------------------------------------- */

