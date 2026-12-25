#include "common/http_safety.h"
#include "common/http_safety_priv.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

struct curl_slist*
mf_http_curl_apply_security(CURL*       curl,
                            const char* resolve_entry,
                            const char* proxy,
                            bool        allow_redirects)
{
    if (!curl) {
        return NULL;
    }
    (void)allow_redirects;
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    /* Never enable automatic libcurl redirects: callers needing 3xx support
     * must follow Location hops manually and re-run mf_http_validate_and_resolve_url. */
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
#if defined(CURLOPT_PROTOCOLS_STR)
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#elif defined(CURLOPT_PROTOCOLS)
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

    if ((!proxy || !proxy[0]) && resolve_entry && resolve_entry[0]) {
        struct curl_slist* resolve_list = curl_slist_append(NULL, resolve_entry);
        if (resolve_list) {
            curl_easy_setopt(curl, CURLOPT_RESOLVE, resolve_list);
        }
        return resolve_list;
    }
    return NULL;
}

size_t
mf_curl_bounded_write_cb(void* contents, size_t size, size_t nmemb, void* userdata)
{
    mf_curl_buf_t* mem = (mf_curl_buf_t*)userdata;
    if (!mem || !contents) {
        return 0;
    }
    if (size != 0 && nmemb > SIZE_MAX / size) {
        mem->overflow = true;
        return 0;
    }
    size_t realsize = size * nmemb;
    size_t limit = mem->max_bytes > 0 ? mem->max_bytes : MF_CURL_MAX_4MB;
    if (realsize > limit || mem->size > limit - realsize) {
        mem->overflow = true;
        return 0;
    }
    size_t needed = mem->size + realsize + 1;
    if (needed > mem->cap) {
        size_t new_cap = mem->cap ? mem->cap : 4096;
        while (new_cap < needed) {
            if (new_cap > (limit + 1) / 2) {
                new_cap = limit + 1;
                break;
            }
            new_cap *= 2;
        }
        if (new_cap < needed) {
            new_cap = needed;
        }
        char* ptr = (char*)realloc(mem->data, new_cap);
        if (!ptr) {
            return 0;
        }
        mem->data = ptr;
        mem->cap = new_cap;
    }
    memcpy(mem->data + mem->size, contents, realsize);
    mem->size += realsize;
    mem->data[mem->size] = '\0';
    return realsize;
}

int
mf_curl_abort_xferinfo_cb(void* clientp,
                          curl_off_t dltotal,
                          curl_off_t dlnow,
                          curl_off_t ultotal,
                          curl_off_t ulnow)
{
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    const atomic_bool* flag = (const atomic_bool*)clientp;
    return (flag && atomic_load_explicit(flag, memory_order_relaxed)) ? 1 : 0;
}

/* -------------------------------------------------------------------------- */
/* mf_http_same_origin / mf_http_is_local_url                                */
/* -------------------------------------------------------------------------- */

/**
 * Extract the normalized origin from a URL: "scheme://host[:port]" (strip trailing /, ignore path/query/fragment).
 * Returns NULL on failure or when omitted (NULL/empty) (omitted URL is treated as same-origin with any config).
 */
static char
ascii_lower(char c)
{
    return (char)tolower((unsigned char)c);
}

static bool
extract_scheme_is_https(const char* url, bool* is_https_out)
{
    if (!url || !is_https_out) {
        return false;
    }
    if (strncasecmp(url, "https://", 8) == 0) {
        *is_https_out = true;
        return true;
    }
    if (strncasecmp(url, "http://", 7) == 0) {
        *is_https_out = false;
        return true;
    }
    return false;
}

bool
mf_http_same_origin(const char* url_a, const char* url_b)
{
    /* NULL or empty string means the request omitted the URL, preserving the semantics of reusing the saved config's own URL */
    if (!url_a || !url_a[0] || !url_b || !url_b[0]) {
        return true;
    }
    bool https_a = false;
    bool https_b = false;
    if (!extract_scheme_is_https(url_a, &https_a) || !extract_scheme_is_https(url_b, &https_b)) {
        return false;
    }
    char host_a[256] = {0}, port_a[16] = {0};
    char host_b[256] = {0}, port_b[16] = {0};
    char norm_a[2048];
    char norm_b[2048];
    /* Normalize case-insensitive scheme header to reuse http_safety_priv_extract_host_and_port */
    snprintf(norm_a, sizeof(norm_a), "%s%s", https_a ? "https://" : "http://",
             url_a + (https_a ? 8 : 7));
    snprintf(norm_b, sizeof(norm_b), "%s%s", https_b ? "https://" : "http://",
             url_b + (https_b ? 8 : 7));
    if (!http_safety_priv_extract_host_and_port(norm_a, host_a, sizeof(host_a), port_a, sizeof(port_a)) ||
        !http_safety_priv_extract_host_and_port(norm_b, host_b, sizeof(host_b), port_b, sizeof(port_b))) {
        return false; /* fail-closed: parse failures or '@' userinfo are always treated as different origin */
    }
    return https_a == https_b && strcmp(host_a, host_b) == 0 && strcmp(port_a, port_b) == 0;
}

bool
mf_http_is_local_url(const char* url)
{
    if (!url || !url[0]) {
        return false;
    }
    bool is_https = false;
    if (!extract_scheme_is_https(url, &is_https)) {
        return false;
    }
    char norm[2048];
    snprintf(norm, sizeof(norm), "%s%s", is_https ? "https://" : "http://",
             url + (is_https ? 8 : 7));
    char host[256] = {0}, port[16] = {0};
    if (!http_safety_priv_extract_host_and_port(norm, host, sizeof(host), port, sizeof(port))) {
        return false; /* Reject '@' userinfo or malformed authority */
    }
    size_t hlen = strlen(host);
    while (hlen > 0 && host[hlen - 1] == '.') {
        host[--hlen] = '\0';
    }
    if (hlen == 0) {
        return false;
    }

    struct in_addr addr;
    if (inet_aton(host, &addr) != 0) {
        uint32_t ip = ntohl(addr.s_addr);
        /* Reject cloud metadata 169.254.0.0/16: never allow it in local checks */
        if ((ip >> 16) == ((169U << 8) | 254U)) {
            return false;
        }
        return (ip >> 24) == 127U ||                 /* 127.0.0.0/8 */
               ip == 0U ||                           /* 0.0.0.0 */
               (ip >> 24) == 10U ||                  /* 10.0.0.0/8 */
               (ip >> 20) == ((172U << 4) | 1U) ||   /* 172.16.0.0/12 */
               (ip >> 16) == ((192U << 8) | 168U);   /* 192.168.0.0/16 */
    }

    struct in6_addr in6;
    if (inet_pton(AF_INET6, host, &in6) == 1) {
        if (IN6_IS_ADDR_LINKLOCAL(&in6)) {
            return false;
        }
        if (IN6_IS_ADDR_V4MAPPED(&in6)) {
            uint32_t v4 = 0;
            memcpy(&v4, &in6.s6_addr[12], sizeof(v4));
            uint32_t ip = ntohl(v4);
            if ((ip >> 16) == ((169U << 8) | 254U)) {
                return false;
            }
            return (ip >> 24) == 127U || ip == 0U || (ip >> 24) == 10U ||
                   (ip >> 20) == ((172U << 4) | 1U) || (ip >> 16) == ((192U << 8) | 168U);
        }
        return IN6_IS_ADDR_LOOPBACK(&in6) || ((in6.s6_addr[0] & 0xfe) == 0xfc);
    }

    (void)ascii_lower;
    return strcmp(host, "localhost") == 0 || strcmp(host, "host.docker.internal") == 0;
}
