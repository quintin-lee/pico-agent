#pragma once

/**
 * @file http_safety.h
 * @brief Unified SSRF protection, DNS pinning (CURLOPT_RESOLVE) and response body limit wrapper for outbound HTTP requests
 *
 * Eliminates ad-hoc or missing SSRF protection at multiple libcurl call sites:
 *  - Uniformly validates certificate, protocol (http/https only), port and target host/IP (blocking loopback, private, CGNAT,
 *    link-local 169.254/16, multicast and IPv4-mapped/ULA IPv6);
 *  - Binds the first valid public IP from getaddrinfo to the CURL handle via CURLOPT_RESOLVE,
 *    fundamentally blocking DNS rebinding TOCTOU attacks between validation and connection;
 *  - Provides a bounded response write callback with a strict maximum byte cap to prevent OOM from malicious upstream responses.
 */

#include <curl/curl.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Default maximum response body limit definition */
#define MF_CURL_MAX_1MB (1U * 1024U * 1024U)
#define MF_CURL_MAX_4MB (4U * 1024U * 1024U)
#define MF_CURL_MAX_8MB (8U * 1024U * 1024U)

/** Bounded libcurl response buffer */
typedef struct {
    char*  data;
    size_t size;
    size_t cap;
    size_t max_bytes;
    bool   overflow;
} mf_curl_buf_t;

/**
 * @brief Check whether a hostname or IP string is private/loopback/reserved (no DNS lookup)
 */
bool mf_http_host_is_private_literal(const char* host);

/**
 * @brief Check whether environment variables configure a non-empty HTTP/HTTPS/ALL proxy
 *
 * Checks HTTPS_PROXY, HTTP_PROXY, ALL_PROXY and their lowercase forms in order.
 */
bool mf_http_env_has_proxy(void);

/**
 * @brief Validate an outbound URL and generate the "host:port:ip" binding string for CURLOPT_RESOLVE
 *
 * @param[in] url target HTTP/HTTPS URL
 * @param[in] max_len maximum allowed URL length (0 means default 2048)
 * @param[in] allow_local whether to allow connecting to localhost / RFC1918 private networks (e.g. explicitly configured
 *                        local Ollama / test mocks); even with allow_local=true the cloud metadata range 169.254.0.0/16 is blocked.
 * @param[in] has_proxy if the request goes through an explicit HTTP/SOCKS proxy, on DNS resolution failure only literal
 *                      validation is performed, skipping local getaddrinfo blocking and not injecting CURLOPT_RESOLVE.
 * @param[out] resolve_entry if non-NULL, writes "host:port:resolved_ip" (for CURLOPT_RESOLVE;
 *                           empty string when the URL is already a literal IP or a proxy is used)
 * @param[in] resolve_cap size of resolve_entry buffer (recommended >= 320)
 * @return int 0 validation passed; -1 invalid URL or SSRF blocked
 */
int mf_http_validate_and_resolve_url(const char* url,
                                     size_t      max_len,
                                     bool        allow_local,
                                     bool        has_proxy,
                                     char*       resolve_entry,
                                     size_t      resolve_cap);

/**
 * @brief Apply unified security options and DNS pinning to a CURL handle
 *
 * Sets CURLOPT_NOSIGNAL=1, restricts protocols to HTTP/HTTPS, disables blind automatic 3xx redirects by default,
 * enables strict TLS certificate/host verification, and sets CURLOPT_RESOLVE when no HTTP proxy is used.
 *
 * @param[in,out] curl libcurl handle
 * @param[in] resolve_entry binding string output by mf_http_validate_and_resolve_url (may be NULL)
 * @param[in] proxy if this request used a proxy, skip CURLOPT_RESOLVE (resolved by the proxy)
 * @return struct curl_slist* resolve list to be freed with curl_slist_free_all() after the request, or NULL
 */
struct curl_slist* mf_http_curl_apply_security(CURL*       curl,
                                               const char* resolve_entry,
                                               const char* proxy,
                                               bool        allow_redirects);

/**
 * @brief libcurl write callback with a strict maximum length limit (userdata must be mf_curl_buf_t*)
 */
size_t mf_curl_bounded_write_cb(void* contents, size_t size, size_t nmemb, void* userdata);

/**
 * @brief XFERINFO callback driven by a cross-thread atomic abort flag: userdata must be atomic_bool*;
 * when true, returns 1 to make curl abort the transfer immediately. Requires CURLOPT_NOPROGRESS=0L.
 */
int mf_curl_abort_xferinfo_cb(void* clientp,
                              curl_off_t dltotal,
                              curl_off_t dlnow,
                              curl_off_t ultotal,
                              curl_off_t ulnow);

/**
 * @brief Check whether two URLs share the same origin (exact scheme + host + port match, ignoring path)
 *
 * Used for safe API key reuse: only reuse a saved secret when the request URL is same-origin with the saved config's base_url.
 * Omitted URLs (NULL or empty) are treated as same-origin.
 */
bool mf_http_same_origin(const char* url_a, const char* url_b);

/**
 * @brief Check whether a URL points to a local address (loopback / RFC1918 / link-local)
 *
 * Uses inet_aton to exclude public integer-form IPv4 and rejects the '@' (userinfo) form, for privacy-sensitive
 * scenarios such as embedding / vision: AI_PRIVACY_RATIO_ONLY forbids sending original images to public endpoints.
 */
bool mf_http_is_local_url(const char* url);

#ifdef __cplusplus
}
#endif
