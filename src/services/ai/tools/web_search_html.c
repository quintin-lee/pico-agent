#include "services/ai/tools/web_search_internal.h"
#include <stdint.h>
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
