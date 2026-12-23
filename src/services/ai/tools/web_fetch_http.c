#include "services/ai/tools/web_search_internal.h"
#include "common/sse_async.h"
#include <curl/curl.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEARCH_USER_AGENT                                                                          \
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "            \
    "Chrome/128.0.0.0 Safari/537.36"
#define DEFAULT_SEARCH_TIMEOUT_MS 8000L
#define DEFAULT_FETCH_TIMEOUT_MS 10000L

/* -------------------------------------------------------------------------- */
/* curl memory write buffer and redirect safety handling                                            */
/* -------------------------------------------------------------------------- */

typedef struct {
    char*  data;
    size_t size;
    size_t cap;
} curl_mem_buf_t;

static size_t
curl_write_mem_cb(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    size_t          total = size * nmemb;
    curl_mem_buf_t* buf = (curl_mem_buf_t*)userdata;
    if (!buf) {
        return 0;
    }
    if (total > (4 * 1024 * 1024) || buf->size > (4 * 1024 * 1024) - total - 1) {
        return 0;
    }
    if (buf->size + total + 1 > buf->cap) {
        size_t new_cap = (buf->cap == 0) ? 16384 : buf->cap * 2;
        while (new_cap < buf->size + total + 1) {
            new_cap *= 2;
        }
        /* Limit a single fetch to 4MB memory buffer to prevent OOM */
        if (new_cap > 4 * 1024 * 1024) {
            new_cap = 4 * 1024 * 1024;
        }
        char* tmp = (char*)realloc(buf->data, new_cap);
        if (!tmp) {
            return 0;
        }
        buf->data = tmp;
        buf->cap = new_cap;
    }
    memcpy(buf->data + buf->size, ptr, total);
    buf->size += total;
    buf->data[buf->size] = '\0';
    return total;
}

typedef struct {
    char location[4096];
    char content_type[128];
} curl_header_state_t;

static size_t
curl_header_location_cb(char* buffer, size_t size, size_t nitems, void* userdata)
{
    size_t               total = size * nitems;
    curl_header_state_t* state = (curl_header_state_t*)userdata;
    if (!state || total < 10) {
        return total;
    }

    if (strncasecmp(buffer, "Location:", 9) == 0) {
        const char* end = buffer + total;
        const char* p = buffer + 9;
        while (p < end && (*p == ' ' || *p == '\t')) {
            p++;
        }
        size_t len = (size_t)(end - p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == '\n' || p[len - 1] == ' ' ||
                           p[len - 1] == '\t')) {
            len--;
        }
        if (len > 0 && len < sizeof(state->location)) {
            memcpy(state->location, p, len);
            state->location[len] = '\0';
        }
    } else if (total >= 13 && strncasecmp(buffer, "Content-Type:", 13) == 0) {
        const char* end = buffer + total;
        const char* p = buffer + 13;
        while (p < end && (*p == ' ' || *p == '\t')) {
            p++;
        }
        const char* stop = p;
        while (stop < end && *stop != ';' && *stop != '\r' && *stop != '\n') {
            stop++;
        }
        while (stop > p && (stop[-1] == ' ' || stop[-1] == '\t')) {
            stop--;
        }
        size_t len = (size_t)(stop - p);
        if (len > 0 && len < sizeof(state->content_type)) {
            for (size_t i = 0; i < len; i++) {
                state->content_type[i] = (char)tolower((unsigned char)p[i]);
            }
            state->content_type[len] = '\0';
        }
    }
    return total;
}

void
mf_bing_normalize_redirect_url(char* target_url, size_t cap)
{
    if (!target_url || cap == 0) {
        return;
    }
    const char* bq = strstr(target_url, "bing.com/?q=");
    if (bq) {
        char   fixed_url[4200];
        size_t pre_len = (size_t)(bq - target_url) + 9; /* "bing.com/" */
        snprintf(fixed_url, sizeof(fixed_url), "%.*ssearch?%s", (int)pre_len, target_url, bq + 10);
        strncpy(target_url, fixed_url, cap - 1);
        target_url[cap - 1] = '\0';
        return;
    }
    const char* bp = strstr(target_url, "bing.com/?");
    if (bp) {
        char   fixed_url[4200];
        size_t pre_len = (size_t)(bp - target_url) + 9; /* "bing.com/" */
        snprintf(fixed_url, sizeof(fixed_url), "%.*ssearch?%s", (int)pre_len, target_url, bp + 10);
        strncpy(target_url, fixed_url, cap - 1);
        target_url[cap - 1] = '\0';
    }
}

size_t
mf_utf8_truncate(char* str, size_t max_bytes)
{
    if (!str) {
        return 0;
    }
    size_t len = strlen(str);
    if (len <= max_bytes) {
        return len;
    }
    size_t cut = max_bytes;
    /* Fall back to UTF-8 continuation byte 10xxxxxx (0x80..0xBF) */
    while (cut > 0 && ((unsigned char)str[cut] & 0xC0) == 0x80) {
        cut--;
    }
    /* Check whether the leading byte before cut got truncated, leaving insufficient continuation bytes */
    if (cut > 0) {
        unsigned char lead = (unsigned char)str[cut - 1];
        if ((lead & 0x80) != 0) {
            size_t need = (lead >= 0xF0) ? 4 : (lead >= 0xE0) ? 3 : (lead >= 0xC0) ? 2 : 1;
            if (max_bytes - (cut - 1) < need) {
                cut--;
            }
        }
    }
    str[cut] = '\0';
    return cut;
}

/**
 * @brief HTTP GET request with multi-hop SSRF security checks
 * @return 0 success; -1 network error/timeout; -2 SSRF blocked; -3 memory error; -4 user cancelled
 */

/* Cooperative cancellation probe: triggered periodically with the curl progress callback. cancel_token comes
 * from the tool context; after the user clicks stop, web_search/fetch_webpage no longer read the upstream to
 * completion (the old implementation had no cancellation at all). */
typedef struct {
    const volatile bool* cancel_token;
} curl_cancel_probe_t;

static int
curl_cancel_progress_cb(
    void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    curl_cancel_probe_t* probe = (curl_cancel_probe_t*)clientp;
    if ((probe && probe->cancel_token && *(probe->cancel_token)) ||
        mf_sse_async_current_is_closed()) {
        return 1; /* Non-zero aborts the transfer (CURLE_ABORTED_BY_CALLBACK) */
    }
    return 0;
}

int
mf_web_curl_http_get_ex(const char*          initial_url,
                        long                 timeout_ms,
                        const char*          accept_header,
                        const char*          extra_header,
                        char**               out_body,
                        size_t*              out_len,
                        long*                out_http_code,
                        char*                out_content_type,
                        size_t               content_type_cap,
                        const volatile bool* cancel_token)
{
    if (out_body) {
        *out_body = NULL;
    }
    if (out_len) {
        *out_len = 0;
    }
    if (out_http_code) {
        *out_http_code = 0;
    }
    if (out_content_type && content_type_cap > 0) {
        out_content_type[0] = '\0';
    }

    if (!initial_url || !mf_ai_rule_validate_url(initial_url, 4200)) {
        return -2; /* SSRF rejection */
    }

    char current_url[4200];
    snprintf(current_url, sizeof(current_url), "%s", initial_url);

    int max_hops = 3;
    for (int hop = 0; hop <= max_hops; hop++) {
        CURL* curl = curl_easy_init();
        if (!curl) {
            return -3;
        }

        curl_mem_buf_t      body_buf = {.data = NULL, .size = 0, .cap = 0};
        curl_header_state_t hdr_state;
        memset(&hdr_state, 0, sizeof(hdr_state));

        struct curl_slist* headers = NULL;
        if (accept_header && accept_header[0]) {
            char               hbuf[256];
            snprintf(hbuf, sizeof(hbuf), "Accept: %s", accept_header);
            struct curl_slist* next = curl_slist_append(headers, hbuf);
            if (!next) {
                curl_slist_free_all(headers);
                curl_easy_cleanup(curl);
                return -3;
            }
            headers = next;
        }
        {
            struct curl_slist* next =
                curl_slist_append(headers, "Accept-Language: zh-CN,zh;q=0.9,en;q=0.8");
            if (!next) {
                curl_slist_free_all(headers);
                curl_easy_cleanup(curl);
                return -3;
            }
            headers = next;
        }
        if (extra_header && extra_header[0]) {
            struct curl_slist* next = curl_slist_append(headers, extra_header);
            if (!next) {
                curl_slist_free_all(headers);
                curl_easy_cleanup(curl);
                return -3;
            }
            headers = next;
        }

        const char* env_proxy = getenv("https_proxy");
        if (!env_proxy) {
            env_proxy = getenv("http_proxy");
        }
        bool has_proxy = (env_proxy && env_proxy[0]);

        char resolve_entry[320] = {0};
        if (mf_http_validate_and_resolve_url(current_url,
                                             sizeof(current_url),
                                             false,
                                             has_proxy,
                                             resolve_entry,
                                             sizeof(resolve_entry)) != 0) {
            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);
            return -2;
        }

        struct curl_slist* resolve_list =
            mf_http_curl_apply_security(curl, resolve_entry, env_proxy, false);
        curl_easy_setopt(curl, CURLOPT_URL, current_url);
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, SEARCH_USER_AGENT);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms > 0 ? timeout_ms : 8000L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 4000L);
        curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)(4 * 1024 * 1024));
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_mem_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body_buf);
        curl_cancel_probe_t probe = {.cancel_token = cancel_token};
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_cancel_progress_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &probe);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_header_location_cb);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hdr_state);

        if (has_proxy) {
            curl_easy_setopt(curl, CURLOPT_PROXY, env_proxy);
        }

        CURLcode res = curl_easy_perform(curl);
        long     http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        if (resolve_list) {
            curl_slist_free_all(resolve_list);
        }
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);

        if (res == CURLE_ABORTED_BY_CALLBACK) {
            free(body_buf.data);
            return -4; /* User cancelled */
        }
        if (res != CURLE_OK) {
            free(body_buf.data);
            return -1;
        }

        /* Check 3xx redirects */
        if (http_code == 301 || http_code == 302 || http_code == 303 || http_code == 307 ||
            http_code == 308) {
            if (hdr_state.location[0] != '\0') {
                char target_url[4200];
                int  tlen_rc = -1;
                if (strncmp(hdr_state.location, "http://", 7) == 0 ||
                    strncmp(hdr_state.location, "https://", 8) == 0) {
                    tlen_rc = snprintf(target_url, sizeof(target_url), "%s", hdr_state.location);
                } else if (hdr_state.location[0] == '/') {
                    /* Absolute path concatenates scheme + host */
                    char scheme_host[1024];
                    scheme_host[0] = '\0';
                    const char* p = strstr(current_url, "://");
                    if (p) {
                        const char* host_end = strchr(p + 3, '/');
                        size_t      len =
                            host_end ? (size_t)(host_end - current_url) : strlen(current_url);
                        if (len < sizeof(scheme_host)) {
                            memcpy(scheme_host, current_url, len);
                            scheme_host[len] = '\0';
                        }
                    }
                    if (scheme_host[0]) {
                        tlen_rc = snprintf(
                            target_url, sizeof(target_url), "%s%s", scheme_host, hdr_state.location);
                    }
                } else if (hdr_state.location[0] == '?') {
                    /* Query parameter replacement */
                    char base_without_q[2048];
                    strncpy(base_without_q, current_url, sizeof(base_without_q) - 1);
                    base_without_q[sizeof(base_without_q) - 1] = '\0';
                    char* qpos = strchr(base_without_q, '?');
                    if (qpos) {
                        *qpos = '\0';
                    }
                    tlen_rc = snprintf(
                        target_url, sizeof(target_url), "%s%s", base_without_q, hdr_state.location);
                } else {
                    /* Relative path concatenates the current URL's directory */
                    char dir_path[2048];
                    strncpy(dir_path, current_url, sizeof(dir_path) - 1);
                    dir_path[sizeof(dir_path) - 1] = '\0';
                    char* qpos = strchr(dir_path, '?');
                    if (qpos) {
                        *qpos = '\0';
                    }
                    char* scheme_sep = strstr(dir_path, "://");
                    char* last_slash = strrchr(dir_path, '/');
                    if (scheme_sep && last_slash && last_slash > scheme_sep + 2) {
                        *(last_slash + 1) = '\0';
                        tlen_rc = snprintf(
                            target_url, sizeof(target_url), "%s%s", dir_path, hdr_state.location);
                    }
                }
                if (tlen_rc <= 0 || (size_t)tlen_rc >= sizeof(target_url)) {
                    free(body_buf.data);
                    return -1;
                }

                /* Validate SSRF safety of the redirect target URL */
                if (!mf_ai_rule_validate_url(target_url, 4200)) {
                    free(body_buf.data);
                    return -2; /* Block redirects to private addresses */
                }

                /* Bing redirect missing /search route auto-normalization */
                mf_bing_normalize_redirect_url(target_url, sizeof(target_url));

                snprintf(current_url, sizeof(current_url), "%s", target_url);
                free(body_buf.data);
                continue; /* Proceed to the next hop request */
            }
        }

        /* Normal response or terminal state */
        if (out_http_code) {
            *out_http_code = http_code;
        }
        if (out_content_type && content_type_cap > 0 && hdr_state.content_type[0]) {
            snprintf(out_content_type, content_type_cap, "%s", hdr_state.content_type);
        }
        if (out_body) {
            *out_body = body_buf.data;
        } else {
            free(body_buf.data);
        }
        if (out_len) {
            *out_len = body_buf.size;
        }
        return 0;
    }

    return -1; /* Exceeded redirect hop limit */
}

int
mf_web_curl_http_get(const char*          initial_url,
                     long                 timeout_ms,
                     const char*          accept_header,
                     char**               out_body,
                     size_t*              out_len,
                     long*                out_http_code,
                     const volatile bool* cancel_token)
{
    return mf_web_curl_http_get_ex(initial_url,
                                   timeout_ms,
                                   accept_header,
                                   NULL,
                                   out_body,
                                   out_len,
                                   out_http_code,
                                   NULL,
                                   0,
                                   cancel_token);
}

/* -------------------------------------------------------------------------- */
/* Text sanitization, HTML tag stripping and entity unescaping                                         */
/* -------------------------------------------------------------------------- */

char*
mf_web_html_unescape_entities(const char* src)
{
    if (!src) {
        return strdup("");
    }
    size_t len = strlen(src);
    char*  out = (char*)malloc(len + 1);
    if (!out) {
        return strdup("");
    }

    size_t i = 0;
    size_t j = 0;
    while (i < len) {
        if (src[i] == '&') {
            if (strncmp(src + i, "&amp;", 5) == 0) {
                out[j++] = '&';
                i += 5;
            } else if (strncmp(src + i, "&quot;", 6) == 0) {
                out[j++] = '"';
                i += 6;
            } else if (strncmp(src + i, "&#39;", 5) == 0 || strncmp(src + i, "&apos;", 6) == 0) {
                out[j++] = '\'';
                i += (src[i + 1] == 'a' ? 6 : 5);
            } else if (strncmp(src + i, "&lt;", 4) == 0) {
                out[j++] = '<';
                i += 4;
            } else if (strncmp(src + i, "&gt;", 4) == 0) {
                out[j++] = '>';
                i += 4;
            } else if (strncmp(src + i, "&nbsp;", 6) == 0) {
                out[j++] = ' ';
                i += 6;
            } else if (strncmp(src + i, "&#183;", 6) == 0) {
                out[j++] = '-';
                i += 6;
            } else if (strncmp(src + i, "&ensp;", 6) == 0 || strncmp(src + i, "&emsp;", 6) == 0) {
                out[j++] = ' ';
                i += 6;
            } else {
                out[j++] = src[i++];
            }
        } else {
            out[j++] = src[i++];
        }
    }
    out[j] = '\0';
    return out;
}

char*
mf_web_html_strip_tags(const char* html)
{
    if (!html) {
        return strdup("");
    }
    size_t len = strlen(html);
    char*  out = (char*)malloc(len + 1);
    if (!out) {
        return strdup("");
    }

    size_t i = 0;
    size_t j = 0;
    bool   in_tag = false;

    while (i < len) {
        /* Skip <script>, <style>, <nav>, <header>, <footer> */
        if (!in_tag && strncasecmp(html + i, "<script", 7) == 0) {
            const char* end = strcasestr(html + i, "</script>");
            if (end) {
                i = (size_t)(end - html) + 9;
                continue;
            }
        }
        if (!in_tag && strncasecmp(html + i, "<style", 6) == 0) {
            const char* end = strcasestr(html + i, "</style>");
            if (end) {
                i = (size_t)(end - html) + 8;
                continue;
            }
        }
        if (!in_tag && strncasecmp(html + i, "<nav", 4) == 0) {
            const char* end = strcasestr(html + i, "</nav>");
            if (end) {
                i = (size_t)(end - html) + 6;
                continue;
            }
        }
        if (!in_tag && strncasecmp(html + i, "<header", 7) == 0) {
            const char* end = strcasestr(html + i, "</header>");
            if (end) {
                i = (size_t)(end - html) + 9;
                continue;
            }
        }
        if (!in_tag && strncasecmp(html + i, "<footer", 7) == 0) {
            const char* end = strcasestr(html + i, "</footer>");
            if (end) {
                i = (size_t)(end - html) + 9;
                continue;
            }
        }

        if (html[i] == '<') {
            in_tag = true;
            i++;
        } else if (html[i] == '>') {
            in_tag = false;
            i++;
            /* After a tag ends, insert a space if the previous char is neither space nor newline */
            if (j > 0 && out[j - 1] != ' ' && out[j - 1] != '\n') {
                out[j++] = ' ';
            }
        } else if (!in_tag) {
            char c = html[i++];
            if (c == '\r' || c == '\t') {
                c = ' ';
            }
            if (c == ' ' && j > 0 && out[j - 1] == ' ') {
                continue; /* Collapse excess spaces */
            }
            if (c == '\n' && j > 1 && out[j - 1] == '\n' && out[j - 2] == '\n') {
                continue; /* Collapse consecutive blank lines */
            }
            out[j++] = c;
        } else {
            i++;
        }
    }
    out[j] = '\0';

    char* unescaped = mf_web_html_unescape_entities(out);
    free(out);
    return unescaped;
}

/* -------------------------------------------------------------------------- */
/* Bing click-tracking URL base64 decode restoration                                          */
/* -------------------------------------------------------------------------- */
