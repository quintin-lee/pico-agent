/**
 * @file test_lsp_transport_units.c
 * @brief Direct unit tests for the LSP stdio frame layer in
 *        src/services/ai/coding/lsp/coding_lsp_transport.c. The frame parser
 *        consumes untrusted bytes from the language server process, so the
 *        header/content-length parsing, the 4 MiB frame cap, split-frame
 *        reassembly, timeout/cancel/EOF status codes and the URI<->path
 *        codec are all security-relevant. The client struct is driven through
 *        a real socketpair (no child process needed).
 */
#include "services/ai/coding/lsp/coding_lsp_priv.h"

#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* ---- helpers ---- */

static coding_lsp_client_t
make_client(int read_fd)
{
    coding_lsp_client_t c;
    memset(&c, 0, sizeof(c));
    c.read_fd = read_fd;
    c.write_fd = -1;
    c.err_fd = -1;
    c.child_pid = -1;
    return c;
}

/* Release the read-path allocations of a STACK-allocated transport client.
 * The read path realloc()s c.rbuf as it fills; without this the buffer leaks
 * (LSan flags it in the sanitize leg). coding_lsp_client_destroy() must NOT be
 * used here: it destroys the embedded pthread locks and free()s the struct
 * pointer, which is only valid for heap clients. The stack locks need no
 * destruction, and the test closes its own socketpair fds. */
static void
free_client(coding_lsp_client_t* c)
{
    free(c->rbuf);
    c->rbuf = NULL;
    c->rcap = 0;
}

/* read_json_status takes an ABSOLUTE monotonic deadline (callers pass
 * coding_lsp_now_ms() + timeout); build one from a relative timeout. */
static int64_t
abs_deadline(int timeout_ms)
{
    return coding_lsp_now_ms() + timeout_ms;
}

static void
feed(int fd, const char* data)
{
    size_t len = strlen(data);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        assert(n > 0);
        off += (size_t)n;
    }
}

static void
feed_n(int fd, const char* data, size_t n)
{
    ssize_t w = write(fd, data, n);
    assert(w == (ssize_t)n);
}

static void
frame(char* out, const char* json)
{
    snprintf(out, 256 + strlen(json), "Content-Length: %zu\r\n\r\n%s", strlen(json), json);
}

/* ---- Content-Length header parsing (via read_json_status) ---- */

static void
test_basic_frame(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    coding_lsp_client_t c = make_client(sv[0]);
    char buf[512];
    frame(buf, "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":42}");
    feed(sv[1], buf);

    char err[128];
    int status = -99;
    csilk_json_t* msg = coding_lsp_read_json_status(&c, abs_deadline(2000), NULL, &status, err, sizeof(err));
    assert(msg != NULL);
    assert(status == 0);
    assert(csilk_json_as_int64(csilk_json_get(msg, "result"), 0) == 42);
    csilk_json_free(msg);
    free_client(&c);
    close(sv[0]);
    close(sv[1]);
}

static void
test_lf_only_header_separator(void)
{
    /* Some servers send bare LF instead of CRLF; the parser must still find
     * the header/body boundary (LSP spec allows either). */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    coding_lsp_client_t c = make_client(sv[0]);
    const char* body = "{\"lf\":true}";
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "Content-Length: %zu\n\n", strlen(body));
    feed(sv[1], hdr);
    feed(sv[1], body);
    csilk_json_t* msg = coding_lsp_read_json(&c, abs_deadline(2000), NULL, NULL, 0);
    assert(msg != NULL);
    assert(csilk_json_as_bool(csilk_json_get(msg, "lf"), false) == true);
    csilk_json_free(msg);
    free_client(&c);
    close(sv[0]);
    close(sv[1]);
}

static void
test_exact_sized_body(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    coding_lsp_client_t c = make_client(sv[0]);
    const char* body = "{\"r\":123}"; /* 10 chars */
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "Content-Length: %zu\r\n\r\n", strlen(body));
    feed(sv[1], hdr);
    feed(sv[1], body);
    csilk_json_t* msg = coding_lsp_read_json(&c, abs_deadline(2000), NULL, NULL, 0);
    assert(msg != NULL);
    assert(csilk_json_as_int64(csilk_json_get(msg, "r"), 0) == 123);
    csilk_json_free(msg);
    free_client(&c);
    close(sv[0]);
    close(sv[1]);
}

static void
test_split_frame_across_reads(void)
{
    /* The frame arrives in three chunks; the reader must reassemble it. */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    coding_lsp_client_t c = make_client(sv[0]);
    const char* body = "{\"split\":true,\"n\":9}";
    char full[256];
    snprintf(full, sizeof(full), "Content-Length: %zu\r\n\r\n%s", strlen(body), body);
    size_t len = strlen(full);
    /* Write in awkward slices with small pauses so each lands separately. */
    feed_n(sv[1], full, 10);
    usleep(20000);
    feed_n(sv[1], full + 10, 7);
    usleep(20000);
    feed_n(sv[1], full + 17, len - 17);
    csilk_json_t* msg = coding_lsp_read_json(&c, abs_deadline(3000), NULL, NULL, 0);
    assert(msg != NULL);
    assert(csilk_json_as_bool(csilk_json_get(msg, "split"), false) == true);
    assert(csilk_json_as_int64(csilk_json_get(msg, "n"), 0) == 9);
    csilk_json_free(msg);
    free_client(&c);
    close(sv[0]);
    close(sv[1]);
}

static void
test_two_frames_back_to_back(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    coding_lsp_client_t c = make_client(sv[0]);
    char b1[256], b2[256];
    frame(b1, "{\"id\":1,\"v\":\"one\"}");
    frame(b2, "{\"id\":2,\"v\":\"two\"}");
    feed(sv[1], b1);
    feed(sv[1], b2);
    csilk_json_t* m1 = coding_lsp_read_json(&c, abs_deadline(2000), NULL, NULL, 0);
    csilk_json_t* m2 = coding_lsp_read_json(&c, abs_deadline(2000), NULL, NULL, 0);
    assert(m1 && m2);
    assert(strcmp(csilk_json_get_string(m1, "v"), "one") == 0);
    assert(strcmp(csilk_json_get_string(m2, "v"), "two") == 0);
    csilk_json_free(m1);
    csilk_json_free(m2);
    free_client(&c);
    close(sv[0]);
    close(sv[1]);
}

static void
test_invalid_content_length(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    coding_lsp_client_t c = make_client(sv[0]);
    /* Missing Content-Length header. */
    feed(sv[1], "X-Whatever: 1\r\n\r\n{}");
    char err[128] = {0};
    assert(coding_lsp_read_json(&c, abs_deadline(500), NULL, err, sizeof(err)) == NULL);
    assert(strstr(err, "Content-Length") != NULL || strstr(err, "invalid") != NULL);

    /* Negative length. */
    coding_lsp_client_t c2 = make_client(sv[0]);
    feed(sv[1], "Content-Length: -5\r\n\r\n{}");
    err[0] = '\0';
    assert(coding_lsp_read_json(&c2, 500, NULL, err, sizeof(err)) == NULL);

    /* Oversized length beyond the 4 MiB cap. */
    coding_lsp_client_t c3 = make_client(sv[0]);
    feed(sv[1], "Content-Length: 99999999\r\n\r\n{}");
    err[0] = '\0';
    assert(coding_lsp_read_json(&c3, 500, NULL, err, sizeof(err)) == NULL);
    free_client(&c);
    free_client(&c2);
    free_client(&c3);
    close(sv[0]);
    close(sv[1]);
}

static void
test_invalid_json_payload(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    coding_lsp_client_t c = make_client(sv[0]);
    feed(sv[1], "Content-Length: 5\r\n\r\n{bad!");
    char err[128] = {0};
    assert(coding_lsp_read_json(&c, abs_deadline(1000), NULL, err, sizeof(err)) == NULL);
    assert(strstr(err, "json") != NULL || strstr(err, "invalid") != NULL);
    free_client(&c);
    close(sv[0]);
    close(sv[1]);
}

static void
test_read_timeout(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    coding_lsp_client_t c = make_client(sv[0]);
    /* No data ever arrives: the read must time out, not hang. */
    char err[128] = {0};
    int status = 0;
    csilk_json_t* msg = coding_lsp_read_json_status(&c, coding_lsp_now_ms() + 150, NULL, &status, err, sizeof(err));
    assert(msg == NULL);
    assert(status == -2); /* timeout */
    free_client(&c);
    close(sv[0]);
    close(sv[1]);
}

static void
test_eof_on_closed_server(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    coding_lsp_client_t c = make_client(sv[0]);
    close(sv[1]); /* server side closed: read sees EOF */
    char err[128] = {0};
    assert(coding_lsp_read_json(&c, abs_deadline(1000), NULL, err, sizeof(err)) == NULL);
    assert(strstr(err, "closed") != NULL || strstr(err, "EOF") != NULL || err[0] != '\0');
    free_client(&c);
    close(sv[0]);
}

static void
test_cancel_flag(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    coding_lsp_client_t c = make_client(sv[0]);
    volatile bool cancel = true;
    char err[128] = {0};
    assert(coding_lsp_read_json(&c, abs_deadline(5000), &cancel, err, sizeof(err)) == NULL);
    assert(strstr(err, "cancel") != NULL);
    free_client(&c);
    close(sv[0]);
    close(sv[1]);
}

static void
test_null_client_safe(void)
{
    char err[64];
    assert(coding_lsp_read_json(NULL, abs_deadline(100), NULL, err, sizeof(err)) == NULL);
    coding_lsp_client_t c = make_client(-1); /* no fd */
    assert(coding_lsp_read_json(&c, abs_deadline(100), NULL, err, sizeof(err)) == NULL);
    free_client(&c);
}

/* ---- URI <-> path codec edge cases ---- */

static void
test_uri_codec_edge_cases(void)
{
    char uri[512], back[512];

    /* Round-trip with spaces, percent signs, CJK and brackets. */
    const char* path = "/tmp/a b/c%d/e[1].c";
    assert(coding_lsp_path_to_uri(path, uri, sizeof(uri)) == 0);
    assert(coding_lsp_uri_to_path(uri, back, sizeof(back)) == 0);
    assert(strcmp(back, path) == 0);

    /* Non-absolute paths are rejected. */
    assert(coding_lsp_path_to_uri("relative/path.c", uri, sizeof(uri)) == -1);
    assert(coding_lsp_path_to_uri(NULL, uri, sizeof(uri)) == -1);
    /* Too-small output buffer is rejected, not overflowed. */
    assert(coding_lsp_path_to_uri("/tmp/x.c", uri, 4) == -1);

    /* file://localhost/ prefix is accepted on decode. */
    assert(coding_lsp_uri_to_path("file://localhost/tmp/x.c", back, sizeof(back)) == 0);
    assert(strcmp(back, "/tmp/x.c") == 0);

    /* Percent-encoded UTF-8 decodes to the original bytes. */
    assert(coding_lsp_uri_to_path("file:///tmp/%E4%B8%AD.c", back, sizeof(back)) == 0);
    assert(strcmp(back, "/tmp/\xE4\xB8\xAD.c") == 0);

    /* Bare (non-file, non-absolute) URIs are rejected. */
    assert(coding_lsp_uri_to_path("http://x/y", back, sizeof(back)) == -1);
    assert(coding_lsp_uri_to_path(NULL, back, sizeof(back)) == -1);

    /* Truncated percent escape stays literal (no out-of-bounds read). */
    assert(coding_lsp_uri_to_path("file:///tmp/%4", back, sizeof(back)) == 0);
    assert(strstr(back, "%4") != NULL);
}

int
main(void)
{
    test_basic_frame();
    test_lf_only_header_separator();
    test_exact_sized_body();
    test_split_frame_across_reads();
    test_two_frames_back_to_back();
    test_invalid_content_length();
    test_invalid_json_payload();
    test_read_timeout();
    test_eof_on_closed_server();
    test_cancel_flag();
    test_null_client_safe();
    test_uri_codec_edge_cases();
    printf("PASS test_lsp_transport_units\n");
    return 0;
}