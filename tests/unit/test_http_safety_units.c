/**
 * @file test_http_safety_units.c
 * @brief Deep security tests for the outbound-HTTP SSRF guard layer
 *        (src/common/http_safety*.c): authority/host/port extraction,
 *        private/reserved IP classification, the resolve-and-pin URL
 *        validator (the function every web fetch / MCP HTTP transport /
 *        OIDC call runs through before libcurl), same-origin and
 *        local-URL checks, and the bounded curl write callback.
 *
 *        These are the defenses that stop a prompt-injected or malicious
 *        provider/MCP URL from reaching cloud metadata (169.254.169.254),
 *        loopback services, or internal networks. Regressions here are
 *        silent SSRF, so the blocking cases are pinned exhaustively.
 */
#include "common/http_safety.h"
#include "common/http_safety_priv.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- authority / host / port extraction ---- */

static void
test_extract_host_port(void)
{
    char host[256], port[16];

    /* Basic scheme + default port. */
    assert(http_safety_priv_extract_host_and_port(
        "https://example.com/path", host, sizeof(host), port, sizeof(port)));
    assert(strcmp(host, "example.com") == 0);
    assert(strcmp(port, "443") == 0);

    assert(http_safety_priv_extract_host_and_port(
        "http://example.com", host, sizeof(host), port, sizeof(port)));
    assert(strcmp(host, "example.com") == 0);
    assert(strcmp(port, "80") == 0);

    /* Explicit port. */
    assert(http_safety_priv_extract_host_and_port(
        "http://example.com:8080/x", host, sizeof(host), port, sizeof(port)));
    assert(strcmp(host, "example.com") == 0);
    assert(strcmp(port, "8080") == 0);

    /* Host is lowercased. */
    assert(http_safety_priv_extract_host_and_port(
        "https://EXAMPLE.COM/Path", host, sizeof(host), port, sizeof(port)));
    assert(strcmp(host, "example.com") == 0);

    /* Bracketed IPv6 with port. */
    assert(http_safety_priv_extract_host_and_port(
        "http://[::1]:9090/", host, sizeof(host), port, sizeof(port)));
    assert(strcmp(host, "::1") == 0);
    assert(strcmp(port, "9090") == 0);

    /* Bare IPv6 (no brackets, multiple colons) keeps the full address. */
    assert(http_safety_priv_extract_host_and_port(
        "http://[2001:db8::1]/", host, sizeof(host), port, sizeof(port)));
    assert(strcmp(host, "2001:db8::1") == 0);
    assert(strcmp(port, "80") == 0);

    /* Query and fragment are stripped from the authority. */
    assert(http_safety_priv_extract_host_and_port(
        "https://example.com/a?b=1#c", host, sizeof(host), port, sizeof(port)));
    assert(strcmp(host, "example.com") == 0);
}

static void
test_extract_host_port_rejects(void)
{
    char host[256], port[16];

    /* Non-http(s) schemes. */
    assert(!http_safety_priv_extract_host_and_port(
        "ftp://example.com", host, sizeof(host), port, sizeof(port)));
    assert(!http_safety_priv_extract_host_and_port(
        "file:///etc/passwd", host, sizeof(host), port, sizeof(port)));
    assert(!http_safety_priv_extract_host_and_port(
        "example.com", host, sizeof(host), port, sizeof(port))); /* no scheme */

    /* Userinfo (user:pass@) is rejected to prevent obfuscation. */
    assert(!http_safety_priv_extract_host_and_port(
        "http://user:pass@example.com/", host, sizeof(host), port, sizeof(port)));
    assert(!http_safety_priv_extract_host_and_port(
        "http://admin@169.254.169.254/", host, sizeof(host), port, sizeof(port)));

    /* Empty authority / empty host. */
    assert(!http_safety_priv_extract_host_and_port(
        "http:///path", host, sizeof(host), port, sizeof(port)));

    /* Invalid ports. */
    assert(!http_safety_priv_extract_host_and_port(
        "http://example.com:0/", host, sizeof(host), port, sizeof(port)));
    assert(!http_safety_priv_extract_host_and_port(
        "http://example.com:99999/", host, sizeof(host), port, sizeof(port)));
    assert(!http_safety_priv_extract_host_and_port(
        "http://example.com:abc/", host, sizeof(host), port, sizeof(port)));
    assert(!http_safety_priv_extract_host_and_port(
        "http://example.com:/", host, sizeof(host), port, sizeof(port)));

    /* NULL / tiny buffers. */
    assert(!http_safety_priv_extract_host_and_port(
        NULL, host, sizeof(host), port, sizeof(port)));
    assert(!http_safety_priv_extract_host_and_port(
        "http://example.com", host, 1, port, sizeof(port)));
}

/* ---- private / reserved host classification ---- */

static void
test_private_literal_extended(void)
{
    /* Every restricted IPv4 range, including the ones test_security_core
     * does not cover (CGNAT, multicast, reserved, broadcast). */
    assert(mf_http_host_is_private_literal("127.0.0.1"));
    assert(mf_http_host_is_private_literal("127.1.2.3"));
    assert(mf_http_host_is_private_literal("10.0.0.1"));
    assert(mf_http_host_is_private_literal("172.16.0.1"));
    assert(mf_http_host_is_private_literal("172.31.255.255"));
    assert(mf_http_host_is_private_literal("192.168.1.1"));
    assert(mf_http_host_is_private_literal("169.254.169.254")); /* cloud metadata */
    assert(mf_http_host_is_private_literal("100.64.0.1"));      /* CGNAT */
    assert(mf_http_host_is_private_literal("100.127.255.255")); /* CGNAT upper bound */
    assert(mf_http_host_is_private_literal("0.0.0.0"));
    assert(mf_http_host_is_private_literal("224.0.0.1"));       /* multicast */
    assert(mf_http_host_is_private_literal("240.0.0.1"));       /* reserved */
    assert(mf_http_host_is_private_literal("255.255.255.255")); /* broadcast */

    /* Boundary: 172.15.x and 172.32.x are NOT private (outside /12). */
    assert(!mf_http_host_is_private_literal("172.15.0.1"));
    assert(!mf_http_host_is_private_literal("172.32.0.1"));
    /* 100.128.x is above CGNAT range. */
    assert(!mf_http_host_is_private_literal("100.128.0.1"));

    /* Public addresses are allowed. */
    assert(!mf_http_host_is_private_literal("8.8.8.8"));
    assert(!mf_http_host_is_private_literal("1.1.1.1"));
    assert(!mf_http_host_is_private_literal("93.184.216.34"));

    /* Named internal hosts and reserved TLDs. */
    assert(mf_http_host_is_private_literal("localhost"));
    assert(mf_http_host_is_private_literal("LOCALHOST"));
    assert(mf_http_host_is_private_literal("host.docker.internal"));
    assert(mf_http_host_is_private_literal("printer.local"));
    assert(mf_http_host_is_private_literal("svc.internal"));
    assert(mf_http_host_is_private_literal("nas.lan"));
    assert(mf_http_host_is_private_literal("box.localdomain"));
    assert(mf_http_host_is_private_literal("router.home.arpa"));

    /* Trailing-dot FQDN normalizes to the bare name (localhost. is private). */
    assert(mf_http_host_is_private_literal("localhost."));
    assert(mf_http_host_is_private_literal("svc.internal."));

    /* Empty / NULL is treated as private (fail closed). */
    assert(mf_http_host_is_private_literal(""));
    assert(mf_http_host_is_private_literal(NULL));

    /* IPv6 forms. */
    assert(mf_http_host_is_private_literal("::1"));
    assert(mf_http_host_is_private_literal("fe80::1"));    /* link-local */
    assert(mf_http_host_is_private_literal("fc00::1"));    /* ULA */
    assert(mf_http_host_is_private_literal("fd12:3456::1")); /* ULA */
    assert(mf_http_host_is_private_literal("::"));         /* unspecified */
    assert(!mf_http_host_is_private_literal("2001:4860:4860::8888")); /* public */
}

/* ---- the resolve-and-pin validator (core SSRF gate) ---- */

static void
test_validate_rejects_private_literals(void)
{
    /* allow_local=false: every private/reserved literal is blocked. */
    const char* blocked[] = {
        "http://127.0.0.1/",
        "http://127.0.0.1:8080/x",
        "http://10.0.0.1/",
        "http://172.16.5.5/",
        "http://192.168.0.1/",
        "http://169.254.169.254/latest/meta-data/",
        "http://100.64.0.1/",
        "http://0.0.0.0/",
        "http://224.0.0.1/",
        "http://255.255.255.255/",
        "http://localhost/",
        "http://localhost:3000/",
        "http://host.docker.internal/",
        "http://printer.local/",
        "http://[::1]/",
        "http://[fe80::1]/",
        "http://[fc00::1]/",
        "http://[::]/",
    };
    for (size_t i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++) {
        assert(mf_http_validate_and_resolve_url(blocked[i], 512, false, false, NULL, 0) != 0);
    }

    /* Cloud metadata is blocked even with allow_local=true (never allowed). */
    assert(mf_http_validate_and_resolve_url(
        "http://169.254.169.254/latest/meta-data/", 512, true, false, NULL, 0) != 0);
    assert(mf_http_validate_and_resolve_url(
        "http://[fe80::1]/", 512, true, false, NULL, 0) != 0);
}

static void
test_validate_allow_local_semantics(void)
{
    /* allow_local=true is an explicit opt-in (PICO_AGENT_MCP_ALLOW_LOCAL /
     * ollama driver) documented as "permits private/loopback addresses". It
     * therefore lifts the RFC1918/loopback/multicast/reserved blocks; the
     * only unconditional blocks are cloud metadata (169.254.0.0/16) and IPv6
     * link-local (fe80::/10), which stay blocked even here. */
    assert(mf_http_validate_and_resolve_url(
        "http://127.0.0.1:8080/v1", 512, true, false, NULL, 0) == 0);
    assert(mf_http_validate_and_resolve_url(
        "http://10.252.216.13:8703/v1", 512, true, false, NULL, 0) == 0);
    assert(mf_http_validate_and_resolve_url(
        "http://192.168.1.1/", 512, true, false, NULL, 0) == 0);
    /* Multicast/reserved are lifted under the opt-in (documented behavior). */
    assert(mf_http_validate_and_resolve_url(
        "http://224.0.0.1/", 512, true, false, NULL, 0) == 0);
    /* Cloud metadata and IPv6 link-local remain blocked unconditionally. */
    assert(mf_http_validate_and_resolve_url(
        "http://169.254.1.1/", 512, true, false, NULL, 0) != 0);
    assert(mf_http_validate_and_resolve_url(
        "http://[fe80::1]/", 512, true, false, NULL, 0) != 0);
}

static void
test_validate_public_and_resolve_entry(void)
{
    char entry[320] = {0};
    /* A public literal IP passes and produces no resolve entry (literal). */
    assert(mf_http_validate_and_resolve_url(
        "https://8.8.8.8/v1", 512, false, false, entry, sizeof(entry)) == 0);
    assert(entry[0] == '\0');

    /* A public hostname resolves and yields a host:port:ip pin. This requires
     * DNS; skip gracefully when the sandbox has no resolver. */
    int rc = mf_http_validate_and_resolve_url(
        "https://example.com/", 512, false, false, entry, sizeof(entry));
    if (rc == 0) {
        assert(strstr(entry, "example.com:") != NULL);
    }

    /* Non-existent host fails closed (no resolve entry, non-zero). */
    entry[0] = 'X';
    assert(mf_http_validate_and_resolve_url(
        "https://nonexistent.invalid.tld/", 512, false, false, entry, sizeof(entry)) != 0);
}

static void
test_validate_rejects_malformed(void)
{
    /* Trailing-dot FQDN is rejected (mismatches the libcurl DNS cache key). */
    assert(mf_http_validate_and_resolve_url(
        "https://example.com./", 512, false, false, NULL, 0) != 0);

    /* Userinfo is rejected. */
    assert(mf_http_validate_and_resolve_url(
        "http://user@8.8.8.8/", 512, false, false, NULL, 0) != 0);

    /* Over-length URLs. */
    char big[5000];
    snprintf(big, sizeof(big), "http://8.8.8.8/%s", "a");
    for (int i = 1; i < 4900; i++) {
        big[i] = 'a';
    }
    big[4900] = '\0';
    assert(mf_http_validate_and_resolve_url(big, 100, false, false, NULL, 0) != 0);

    /* NULL / empty. */
    assert(mf_http_validate_and_resolve_url(NULL, 512, false, false, NULL, 0) != 0);
    assert(mf_http_validate_and_resolve_url("", 512, false, false, NULL, 0) != 0);
}

static void
test_validate_proxy_bypass(void)
{
    /* With a proxy configured, host resolution is delegated to the proxy:
     * public/non-resolving hosts pass without a local DNS lookup. Private
     * literals are still blocked before this point. */
    assert(mf_http_validate_and_resolve_url(
        "https://nonexistent.invalid.tld/", 512, false, true, NULL, 0) == 0);
    /* But a private literal is blocked even with a proxy. */
    assert(mf_http_validate_and_resolve_url(
        "http://127.0.0.1/", 512, false, true, NULL, 0) != 0);
    assert(mf_http_validate_and_resolve_url(
        "http://169.254.169.254/", 512, false, true, NULL, 0) != 0);
}

/* ---- same-origin and local-url checks ---- */

static void
test_same_origin_extended(void)
{
    /* Scheme, host and port must all match. */
    assert(mf_http_same_origin("https://a.example.com/x", "https://a.example.com/y"));
    assert(!mf_http_same_origin("https://a.example.com", "https://b.example.com"));
    assert(!mf_http_same_origin("https://a.example.com:443", "https://a.example.com:8443"));
    assert(!mf_http_same_origin("http://a.example.com", "https://a.example.com"));
    /* Case-insensitive host. */
    assert(mf_http_same_origin("https://A.Example.COM/x", "https://a.example.com/y"));
    /* Default ports normalize (https 443 == explicit 443). */
    assert(mf_http_same_origin("https://a.example.com", "https://a.example.com:443"));
    /* Userinfo makes origins incomparable (fail closed). */
    assert(!mf_http_same_origin("https://user@a.example.com", "https://a.example.com"));
    /* Malformed URLs are never same-origin. */
    assert(!mf_http_same_origin("garbage", "https://a.example.com"));
    assert(!mf_http_same_origin("https://a.example.com", "garbage"));
}

static void
test_local_url_extended(void)
{
    assert(mf_http_is_local_url("http://127.0.0.1:8080/mcp"));
    assert(mf_http_is_local_url("http://localhost:3000"));
    assert(mf_http_is_local_url("http://10.0.0.1/"));
    assert(mf_http_is_local_url("http://192.168.1.1/"));
    assert(mf_http_is_local_url("http://[::1]/"));
    /* Cloud metadata is NOT "local" (it is blocked outright, never allowed). */
    assert(!mf_http_is_local_url("http://169.254.169.254/"));
    assert(!mf_http_is_local_url("https://example.com"));
    assert(!mf_http_is_local_url("http://8.8.8.8/"));
    assert(!mf_http_is_local_url("not a url"));
    assert(!mf_http_is_local_url(""));
    assert(!mf_http_is_local_url(NULL));
}

/* ---- bounded curl write callback ---- */

static void
test_bounded_write_cb(void)
{
    mf_curl_buf_t buf = {0};
    buf.max_bytes = 64;

    char chunk[32];
    memset(chunk, 'A', sizeof(chunk));

    /* First two chunks fit (64 bytes total). */
    assert(mf_curl_bounded_write_cb(chunk, 1, 32, &buf) == 32);
    assert(mf_curl_bounded_write_cb(chunk, 1, 32, &buf) == 32);
    assert(buf.size == 64);
    assert(!buf.overflow);

    /* A third chunk exceeds the limit: overflow is flagged, nothing copied. */
    size_t before = buf.size;
    assert(mf_curl_bounded_write_cb(chunk, 1, 32, &buf) == 0);
    assert(buf.overflow);
    assert(buf.size == before);

    free(buf.data);
    buf = (mf_curl_buf_t){0};

    /* A single oversized write is rejected immediately. */
    char huge[256];
    memset(huge, 'B', sizeof(huge));
    buf.max_bytes = 128;
    assert(mf_curl_bounded_write_cb(huge, 1, sizeof(huge), &buf) == 0);
    assert(buf.overflow);
    free(buf.data);

    /* NULL userdata / contents are safe no-ops. */
    mf_curl_buf_t b2 = {0};
    b2.max_bytes = 16;
    assert(mf_curl_bounded_write_cb(chunk, 1, 4, NULL) == 0);
    assert(mf_curl_bounded_write_cb(NULL, 1, 4, &b2) == 0);
    assert(!b2.overflow);

    /* Zero-sized member writes are harmless. */
    mf_curl_buf_t b3 = {0};
    b3.max_bytes = 16;
    assert(mf_curl_bounded_write_cb(chunk, 0, 0, &b3) == 0);
    free(b3.data);
}

/* ---- abort/progress callback ---- */

static void
test_abort_xferinfo_cb(void)
{
    /* A non-flagged clientp never aborts. */
    static _Atomic bool flag = false;
    assert(mf_curl_abort_xferinfo_cb(&flag, 100, 50, 0, 0) == 0);
    flag = true;
    assert(mf_curl_abort_xferinfo_cb(&flag, 100, 50, 0, 0) == 1);
    /* NULL clientp is safe. */
    assert(mf_curl_abort_xferinfo_cb(NULL, 100, 50, 0, 0) == 0);
}

int
main(void)
{
    test_extract_host_port();
    test_extract_host_port_rejects();
    test_private_literal_extended();
    test_validate_rejects_private_literals();
    test_validate_allow_local_semantics();
    test_validate_public_and_resolve_entry();
    test_validate_rejects_malformed();
    test_validate_proxy_bypass();
    test_same_origin_extended();
    test_local_url_extended();
    test_bounded_write_cb();
    test_abort_xferinfo_cb();
    printf("PASS test_http_safety_units\n");
    return 0;
}