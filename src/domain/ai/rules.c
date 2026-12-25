#include "domain/ai/rules.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <netdb.h>

int
mf_ai_rule_validate_session_title(
    const char* title, char* out_title, size_t out_cap, char* err_buf, size_t err_len)
{
    if (!out_title || out_cap == 0) {
        return -1;
    }

    if (!title || !title[0]) {
        snprintf(out_title, out_cap, "New chat");
        return 0;
    }

    size_t len = strlen(title);
    if (len > 128) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "Session title must not exceed 128 characters");
        }
        return -1;
    }

    snprintf(out_title, out_cap, "%s", title);
    return 0;
}

int
mf_ai_rule_clamp_context_size(int requested_size)
{
    if (requested_size < 5) {
        return 5;
    }
    if (requested_size > 100) {
        return 100;
    }
    return requested_size;
}

int
mf_ai_rule_calculate_token_cost_ex(int64_t prompt_tokens,
                                   int64_t cached_tokens,
                                   int64_t completion_tokens,
                                   double  prompt_unit_price,
                                   double  cached_prompt_unit_price,
                                   double  completion_unit_price,
                                   double* out_cost)
{
    if (!out_cost) {
        return -1;
    }
    if (prompt_tokens < 0 || cached_tokens < 0 || completion_tokens < 0 ||
        prompt_unit_price < 0 || cached_prompt_unit_price < 0 || completion_unit_price < 0) {
        return -1;
    }
    int64_t eff_cached = cached_tokens > prompt_tokens ? prompt_tokens : cached_tokens;
    int64_t uncached = prompt_tokens - eff_cached;
    double  cost = (uncached * prompt_unit_price + eff_cached * cached_prompt_unit_price +
                    completion_tokens * completion_unit_price) /
                   1000000.0;
    *out_cost = cost;
    return 0;
}

int
mf_ai_rule_calculate_token_cost(int64_t prompt_tokens,
                                int64_t completion_tokens,
                                double  prompt_unit_price,
                                double  completion_unit_price,
                                double* out_cost)
{
    return mf_ai_rule_calculate_token_cost_ex(prompt_tokens,
                                              0,
                                              completion_tokens,
                                              prompt_unit_price,
                                              prompt_unit_price,
                                              completion_unit_price,
                                              out_cost);
}

double
mf_ai_rule_cached_input_multiplier(const char* model, const char* driver)
{
    if (driver && (strstr(driver, "anthropic") || strstr(driver, "claude") ||
                   strstr(driver, "dashscope"))) {
        return 0.10;
    }
    if (driver && strstr(driver, "gemini")) {
        return 0.25;
    }
    if (model) {
        if (strstr(model, "claude") || strstr(model, "deepseek")) {
            return 0.10;
        }
        if (strstr(model, "gemini")) {
            return 0.25;
        }
    }
    return 0.50;
}

int
mf_ai_rule_model_prices(const char*   provider,
                        const char*   model,
                        const double* provider_in,
                        const double* provider_out,
                        double*       out_in,
                        double*       out_out)
{
    if (!out_in || !out_out) {
        return -1;
    }
    if ((provider_in && *provider_in < 0.0) || (provider_out && *provider_out < 0.0)) {
        return -1;
    }
    /* Default price table (more specific model names matched first) */
    double in_p = 0.50;
    double out_p = 1.50;
    if (model && (strstr(model, "gpt-4o-mini") || strstr(model, "4o-mini"))) {
        in_p = 0.15;
        out_p = 0.60;
    } else if (model && strstr(model, "gpt-4.1-mini")) {
        in_p = 0.40;
        out_p = 1.60;
    } else if (model && strstr(model, "gpt-4.1-nano")) {
        in_p = 0.10;
        out_p = 0.40;
    } else if (model && strstr(model, "gpt-4.1")) {
        in_p = 2.00;
        out_p = 8.00;
    } else if (model && strstr(model, "gpt-5-mini")) {
        in_p = 0.25;
        out_p = 2.00;
    } else if (model && strstr(model, "gpt-5")) {
        in_p = 1.25;
        out_p = 10.00;
    } else if (model && (strstr(model, "o3-mini") || strstr(model, "o4-mini"))) {
        in_p = 1.10;
        out_p = 4.40;
    } else if (model && strstr(model, "o1-mini")) {
        in_p = 1.10;
        out_p = 4.40;
    } else if (model && strstr(model, "o3")) {
        in_p = 2.00;
        out_p = 8.00;
    } else if (model && strstr(model, "o1")) {
        in_p = 15.00;
        out_p = 60.00;
    } else if (model && (strstr(model, "gpt-4o") || strstr(model, "gpt-4"))) {
        in_p = 2.50;
        out_p = 10.00;
    } else if (model && strstr(model, "claude") && strstr(model, "opus")) {
        in_p = 15.00;
        out_p = 75.00;
    } else if (model && strstr(model, "claude") && strstr(model, "haiku")) {
        in_p = 0.80;
        out_p = 4.00;
    } else if (model && strstr(model, "claude")) {
        in_p = 3.00;
        out_p = 15.00;
    } else if (model && strstr(model, "gemini-2.5-pro")) {
        in_p = 1.25;
        out_p = 10.00;
    } else if (model && (strstr(model, "gemini-2.5-flash") || strstr(model, "gemini-2.0-flash"))) {
        in_p = 0.15;
        out_p = 0.60;
    } else if ((provider && strstr(provider, "deepseek")) || (model && strstr(model, "deepseek"))) {
        in_p = 0.14;
        out_p = 0.28;
    } else if ((provider && strstr(provider, "qwen")) || (model && strstr(model, "qwen"))) {
        in_p = 0.20;
        out_p = 0.60;
    }
    if (provider && strstr(provider, "ollama")) {
        in_p = 0.0;
        out_p = 0.0;
    }
    /* Per-side override by configured price: >0 fields take effect, <=0 fields keep the default table value */
    if (provider_in && *provider_in > 0.0) {
        in_p = *provider_in;
    }
    if (provider_out && *provider_out > 0.0) {
        out_p = *provider_out;
    }
    *out_in = in_p;
    *out_out = out_p;
    return 0;
}

bool
mf_ai_rule_is_safe_provider(const char* provider_id)
{
    if (!provider_id || !provider_id[0]) {
        return false;
    }
    size_t len = strlen(provider_id);
    if (len > 32) {
        return false;
    }

    for (size_t i = 0; i < len; i++) {
        char ch = provider_id[i];
        if (!isalnum((unsigned char)ch) && ch != '_' && ch != '-') {
            return false;
        }
    }
    return true;
}

static bool
url_host_is_internal(const char* host)
{
    if (!host || !host[0]) {
        return true;
    }

    char   buf[256];
    size_t n = strlen(host);
    if (n >= sizeof(buf)) {
        n = sizeof(buf) - 1;
    }
    for (size_t i = 0; i < n; i++) {
        buf[i] = (char)tolower((unsigned char)host[i]);
    }
    buf[n] = '\0';

    /* Strip any leading user@ prefix */
    const char* hostpart = buf;
    const char* at = strchr(buf, '@');
    if (at) {
        hostpart = at + 1;
    }

    /* Handle IPv6 [::1] brackets and port removal */
    char hbuf[256];
    if (hostpart[0] == '[') {
        const char* end_bracket = strchr(hostpart, ']');
        if (end_bracket) {
            size_t blen = (size_t)(end_bracket - (hostpart + 1));
            if (blen >= sizeof(hbuf)) {
                blen = sizeof(hbuf) - 1;
            }
            memcpy(hbuf, hostpart + 1, blen);
            hbuf[blen] = '\0';
            hostpart = hbuf;
        }
    } else {
        size_t copy_len = strlen(hostpart);
        if (copy_len >= sizeof(hbuf)) {
            copy_len = sizeof(hbuf) - 1;
        }
        memcpy(hbuf, hostpart, copy_len);
        hbuf[copy_len] = '\0';
        char* first_colon = strchr(hbuf, ':');
        char* last_colon = strrchr(hbuf, ':');
        /* Strip the port only for a single colon (host:port); multiple colons indicate a bare IPv6 address (e.g. ::1) */
        if (first_colon && first_colon == last_colon) {
            *first_colon = '\0';
        }
        hostpart = hbuf;
    }

    if (!hostpart[0] || strcmp(hostpart, "localhost") == 0) {
        return true;
    }

    /* Directly block common private LAN / reserved top-level domains */
    size_t hlen = strlen(hostpart);
    if ((hlen > 6 && strcmp(hostpart + hlen - 6, ".local") == 0) ||
        (hlen > 9 && strcmp(hostpart + hlen - 9, ".internal") == 0) ||
        (hlen > 4 && strcmp(hostpart + hlen - 4, ".lan") == 0) ||
        (hlen > 12 && strcmp(hostpart + hlen - 12, ".localdomain") == 0) ||
        (hlen > 10 && strcmp(hostpart + hlen - 10, ".home.arpa") == 0)) {
        return true;
    }

    /* Use inet_aton to check IPv4 (supports dotted decimal, octal, hex, plain integer and 0) */
    struct in_addr in4;
    if (inet_aton(hostpart, &in4)) {
        uint32_t ip = ntohl(in4.s_addr);
        if ((ip >> 24) == 127 ||                /* 127.0.0.0/8 loopback */
            (ip >> 24) == 10 ||                 /* 10.0.0.0/8 private */
            (ip >> 20) == ((172 << 4) | 1) ||   /* 172.16.0.0/12 (172.16-172.31) */
            (ip >> 16) == ((192 << 8) | 168) || /* 192.168.0.0/16 private */
            (ip >> 16) == ((169 << 8) | 254) || /* 169.254.0.0/16 link-local */
            (ip >> 24) == 0 ||                  /* 0.0.0.0/8 and 0 */
            ip == 0xFFFFFFFF) {                 /* 255.255.255.255 broadcast */
            return true;
        }
        return false;
    }

    /* Use inet_pton to check standard IPv6 and IPv4-mapped IPv6 */
    struct in6_addr in6;
    if (inet_pton(AF_INET6, hostpart, &in6) == 1) {
        if (IN6_IS_ADDR_LOOPBACK(&in6) || IN6_IS_ADDR_LINKLOCAL(&in6) ||
            IN6_IS_ADDR_SITELOCAL(&in6) || IN6_IS_ADDR_UNSPECIFIED(&in6)) {
            return true;
        }
        if (IN6_IS_ADDR_V4MAPPED(&in6)) {
            uint32_t v4 = ntohl(*(const uint32_t*)&in6.s6_addr[12]);
            if ((v4 >> 24) == 127 || (v4 >> 24) == 10 || (v4 >> 20) == ((172 << 4) | 1) ||
                (v4 >> 16) == ((192 << 8) | 168) || (v4 >> 16) == ((169 << 8) | 254) ||
                (v4 >> 24) == 0 || v4 == 0xFFFFFFFF) {
                return true;
            }
        }
        /* Unique local IPv6 fc00::/7 (including fc00:: and fd00::) */
        if ((in6.s6_addr[0] & 0xfe) == 0xfc) {
            return true;
        }
        return false;
    }

    /* Fallback textual prefix match */
    if (strncmp(hostpart, "127.", 4) == 0 || strcmp(hostpart, "0.0.0.0") == 0 ||
        strncmp(hostpart, "10.", 3) == 0 || strncmp(hostpart, "192.168.", 8) == 0 ||
        strncmp(hostpart, "169.254.", 8) == 0 || strcmp(hostpart, "::1") == 0 ||
        strcmp(hostpart, "::") == 0) {
        return true;
    }

    /* Deep hostname check: resolve the target hostname's real IPs via getaddrinfo to prevent hostnames pointing to private networks (SSRF/DNS Rebinding) */
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* addr_res = NULL;
    if (getaddrinfo(hostpart, NULL, &hints, &addr_res) == 0 && addr_res) {
        bool resolved_internal = false;
        for (struct addrinfo* it = addr_res; it != NULL; it = it->ai_next) {
            if (it->ai_family == AF_INET) {
                struct sockaddr_in* s4 = (struct sockaddr_in*)it->ai_addr;
                uint32_t            ip = ntohl(s4->sin_addr.s_addr);
                if ((ip >> 24) == 127 || (ip >> 24) == 10 || (ip >> 20) == ((172 << 4) | 1) ||
                    (ip >> 16) == ((192 << 8) | 168) || (ip >> 16) == ((169 << 8) | 254) ||
                    (ip >> 24) == 0 || ip == 0xFFFFFFFF) {
                    resolved_internal = true;
                    break;
                }
            } else if (it->ai_family == AF_INET6) {
                struct sockaddr_in6* s6 = (struct sockaddr_in6*)it->ai_addr;
                if (IN6_IS_ADDR_LOOPBACK(&s6->sin6_addr) || IN6_IS_ADDR_LINKLOCAL(&s6->sin6_addr) ||
                    IN6_IS_ADDR_SITELOCAL(&s6->sin6_addr) ||
                    IN6_IS_ADDR_UNSPECIFIED(&s6->sin6_addr)) {
                    resolved_internal = true;
                    break;
                }
                if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr)) {
                    uint32_t v4 = ntohl(*(const uint32_t*)&s6->sin6_addr.s6_addr[12]);
                    if ((v4 >> 24) == 127 || (v4 >> 24) == 10 || (v4 >> 20) == ((172 << 4) | 1) ||
                        (v4 >> 16) == ((192 << 8) | 168) || (v4 >> 16) == ((169 << 8) | 254) ||
                        (v4 >> 24) == 0 || v4 == 0xFFFFFFFF) {
                        resolved_internal = true;
                        break;
                    }
                }
                if ((s6->sin6_addr.s6_addr[0] & 0xfe) == 0xfc) {
                    resolved_internal = true;
                    break;
                }
            }
        }
        freeaddrinfo(addr_res);
        if (resolved_internal) {
            return true;
        }
    }

    return false;
}

bool
mf_ai_rule_validate_url(const char* url, size_t max_len)
{
    if (!url || !url[0]) {
        return false;
    }
    if (max_len == 0 || max_len > 4200) {
        max_len = 4200;
    }
    size_t len = strlen(url);
    if (len > max_len) {
        return false;
    }
    if (!(strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0)) {
        return false;
    }

    /* Resolve host */
    const char* p = url + (url[0] == 'h' && strncmp(url, "https://", 8) == 0 ? 8 : 7);
    const char* host_start = p;
    if (*p == '[') {
        /* IPv6 */
        while (*p && *p != ']' && *p != '/' && *p != '?' && *p != '#') {
            p++;
        }
        if (*p == ']') {
            p++;
        }
    }
    while (*p && *p != '/' && *p != '?' && *p != '#') {
        p++;
    }

    char   host[256];
    size_t hl = (size_t)(p - host_start);
    if (hl == 0 || hl >= sizeof(host)) {
        return false;
    }
    memcpy(host, host_start, hl);
    host[hl] = '\0';

    return !url_host_is_internal(host);
}
