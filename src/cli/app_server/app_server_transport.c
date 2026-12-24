#include "cli/app_server/app_server_priv.h"
#include "cli/exec/coding_cli.h"
#include "cli/exec/coding_cli_priv.h"

#include <arpa/inet.h>
#include <curl/curl.h>
#include <errno.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static bool
ws_read_exact(int fd, uint8_t* buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (r == 0) return false;
        got += (size_t)r;
    }
    return true;
}

static bool
ws_write_all(int fd, const uint8_t* buf, size_t n)
{
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, buf + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) return false;
        off += (size_t)w;
    }
    return true;
}

static int
ws_send_frame(int fd, uint8_t opcode, const uint8_t* payload, size_t len, bool mask_frame)
{
    uint8_t hdr[14];
    size_t  hlen = 0;
    hdr[hlen++] = (uint8_t)(0x80U | (opcode & 0x0FU));
    uint8_t mbit = mask_frame ? 0x80U : 0x00U;
    if (len < 126) {
        hdr[hlen++] = (uint8_t)(mbit | (uint8_t)len);
    } else if (len <= 0xFFFFU) {
        hdr[hlen++] = (uint8_t)(mbit | 126U);
        hdr[hlen++] = (uint8_t)((len >> 8) & 0xFFU);
        hdr[hlen++] = (uint8_t)(len & 0xFFU);
    } else {
        hdr[hlen++] = (uint8_t)(mbit | 127U);
        uint64_t l64 = (uint64_t)len;
        for (int i = 7; i >= 0; i--) {
            hdr[hlen++] = (uint8_t)((l64 >> (i * 8)) & 0xFFU);
        }
    }
    uint8_t mask[4] = {0, 0, 0, 0};
    if (mask_frame) {
        if (RAND_bytes(mask, 4) != 1) {
            mask[0] = 0x37; mask[1] = 0xFA; mask[2] = 0x21; mask[3] = 0x3D;
        }
        memcpy(hdr + hlen, mask, 4);
        hlen += 4;
    }
    if (!ws_write_all(fd, hdr, hlen)) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    if (!mask_frame) {
        return ws_write_all(fd, payload, len) ? 0 : -1;
    }
    uint8_t* masked = (uint8_t*)malloc(len);
    if (!masked) {
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        masked[i] = payload[i] ^ mask[i & 3U];
    }
    bool ok = ws_write_all(fd, masked, len);
    free(masked);
    return ok ? 0 : -1;
}

int
app_srv_ws_send_text(int fd, const char* data, size_t len)
{
    if (fd < 0) return -1;
    return ws_send_frame(fd, 0x01U, (const uint8_t*)(data ? data : ""), len, false);
}

int
app_srv_ws_read_text(int fd, char** out_buf, size_t* out_len)
{
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;
    if (fd < 0) return -1;

    for (;;) {
        uint8_t hdr2[2];
        if (!ws_read_exact(fd, hdr2, 2)) {
            return 0;
        }
        uint8_t  opcode = hdr2[0] & 0x0FU;
        bool     masked = (hdr2[1] & 0x80U) != 0;
        uint64_t plen = (uint64_t)(hdr2[1] & 0x7FU);
        if (plen == 126) {
            uint8_t ext[2];
            if (!ws_read_exact(fd, ext, 2)) return -1;
            plen = ((uint64_t)ext[0] << 8) | (uint64_t)ext[1];
        } else if (plen == 127) {
            uint8_t ext[8];
            if (!ws_read_exact(fd, ext, 8)) return -1;
            plen = 0;
            for (int i = 0; i < 8; i++) {
                plen = (plen << 8) | (uint64_t)ext[i];
            }
        }
        if (plen > 4ULL * 1024ULL * 1024ULL) {
            return -1;
        }
        uint8_t mask[4] = {0, 0, 0, 0};
        if (masked && !ws_read_exact(fd, mask, 4)) {
            return -1;
        }
        uint8_t* payload = (uint8_t*)malloc((size_t)plen + 1);
        if (!payload) {
            return -1;
        }
        if (plen > 0 && !ws_read_exact(fd, payload, (size_t)plen)) {
            free(payload);
            return -1;
        }
        if (masked) {
            for (size_t i = 0; i < (size_t)plen; i++) {
                payload[i] ^= mask[i & 3U];
            }
        }
        payload[plen] = '\0';

        if (opcode == 0x08U) {
            (void)ws_send_frame(fd, 0x08U, NULL, 0, false);
            free(payload);
            return 0;
        }
        if (opcode == 0x09U) {
            (void)ws_send_frame(fd, 0x0AU, payload, (size_t)plen, false);
            free(payload);
            continue;
        }
        if (opcode == 0x0AU) {
            free(payload);
            continue;
        }
        if (opcode == 0x01U || opcode == 0x02U) {
            if (out_buf) {
                *out_buf = (char*)payload;
            } else {
                free(payload);
            }
            if (out_len) {
                *out_len = (size_t)plen;
            }
            return 1;
        }
        free(payload);
    }
}

static bool
ws_parse_host_port(const char* host_port, char* out_host, size_t hcap, int* out_port)
{
    if (!host_port || !out_host || hcap == 0 || !out_port) return false;
    const char* slash = strchr(host_port, '/');
    size_t      len = slash ? (size_t)(slash - host_port) : strlen(host_port);
    char        tmp[256];
    if (len == 0 || len >= sizeof(tmp)) return false;
    memcpy(tmp, host_port, len);
    tmp[len] = '\0';
    char* colon = strrchr(tmp, ':');
    if (!colon) {
        if (len >= hcap) return false;
        memcpy(out_host, tmp, len + 1);
        *out_port = 8765;
        return true;
    }
    *colon = '\0';
    const char* host_src = tmp[0] ? tmp : "127.0.0.1";
    size_t      host_len = strlen(host_src);
    if (host_len >= hcap) return false;
    memcpy(out_host, host_src, host_len + 1);
    int p = atoi(colon + 1);
    if (p < 0 || p > 65535) return false;
    *out_port = p;
    return true;
}

int
app_srv_listen_ws(const char* host_port, int* out_port)
{
    char host[128] = {0};
    int  port = 0;
    if (!ws_parse_host_port(host_port, host, sizeof(host), &port)) {
        fprintf(stderr, "app-server: invalid ws:// address: %s\n", host_port ? host_port : "");
        return -1;
    }
    bool is_loopback = (strcmp(host, "127.0.0.1") == 0 || strcasecmp(host, "localhost") == 0);
    if (!is_loopback) {
        const char* allow = getenv("PICO_AGENT_ALLOW_REMOTE_WS");
        if (!(allow && strcmp(allow, "1") == 0)) {
            fprintf(stderr,
                    "app-server: refusing non-loopback ws:// bind (%s); set PICO_AGENT_ALLOW_REMOTE_WS=1 to override\n",
                    host);
            return -1;
        }
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (strcasecmp(host, "localhost") == 0) {
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    } else if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        close(fd);
        return -1;
    }
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "app-server: ws bind(%s:%d) failed: %s\n", host, port, strerror(errno));
        close(fd);
        return -1;
    }
    if (listen(fd, 4) != 0) {
        close(fd);
        return -1;
    }
    struct sockaddr_in bound;
    socklen_t          blen = sizeof(bound);
    int                bport = port;
    if (getsockname(fd, (struct sockaddr*)&bound, &blen) == 0) {
        bport = ntohs(bound.sin_port);
    }
    if (out_port) *out_port = bport;
    fprintf(stderr, "app-server listening on ws://%s:%d\n", host, bport);
    fflush(stderr);
    return fd;
}

static bool
ws_compute_accept(const char* client_key, char* out_b64, size_t cap)
{
    static const char k_guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    if (!client_key || !out_b64 || cap < 32) return false;
    char combined[256];
    int  clen = snprintf(combined, sizeof(combined), "%s%s", client_key, k_guid);
    if (clen <= 0 || (size_t)clen >= sizeof(combined)) return false;
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int  dlen = 0;
    if (EVP_Digest(combined, (size_t)clen, digest, &dlen, EVP_sha1(), NULL) != 1 || dlen != 20) {
        return false;
    }
    unsigned char b64[64];
    int           bl = EVP_EncodeBlock(b64, digest, (int)dlen);
    if (bl <= 0 || (size_t)bl >= cap) return false;
    memcpy(out_b64, b64, (size_t)bl);
    out_b64[bl] = '\0';
    return true;
}

int
app_srv_ws_accept_handshake(int listen_fd)
{
    int cfd = accept(listen_fd, NULL, NULL);
    if (cfd < 0) return -1;
    char   req[8192];
    size_t rlen = 0;
    while (rlen + 1 < sizeof(req)) {
        ssize_t r = read(cfd, req + rlen, sizeof(req) - 1 - rlen);
        if (r <= 0) {
            close(cfd);
            return -1;
        }
        rlen += (size_t)r;
        req[rlen] = '\0';
        if (strstr(req, "\r\n\r\n") != NULL) break;
    }
    const char* key_hdr = NULL;
    for (const char* p = req; *p; ) {
        if (strncasecmp(p, "Sec-WebSocket-Key:", 18) == 0) {
            key_hdr = p + 18;
            break;
        }
        const char* nl = strstr(p, "\r\n");
        if (!nl) break;
        p = nl + 2;
    }
    if (!key_hdr) {
        const char* bad = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
        (void)ws_write_all(cfd, (const uint8_t*)bad, strlen(bad));
        close(cfd);
        return -1;
    }
    while (*key_hdr == ' ' || *key_hdr == '\t') key_hdr++;
    char   key[160];
    size_t klen = 0;
    while (*key_hdr && *key_hdr != '\r' && *key_hdr != '\n' && klen + 1 < sizeof(key)) {
        key[klen++] = *key_hdr++;
    }
    while (klen > 0 && (key[klen - 1] == ' ' || key[klen - 1] == '\t')) klen--;
    key[klen] = '\0';

    char accept_b64[64];
    if (!ws_compute_accept(key, accept_b64, sizeof(accept_b64))) {
        close(cfd);
        return -1;
    }
    char resp[512];
    int  n = snprintf(resp,
                      sizeof(resp),
                      "HTTP/1.1 101 Switching Protocols\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: %s\r\n\r\n",
                      accept_b64);
    if (n <= 0 || !ws_write_all(cfd, (const uint8_t*)resp, (size_t)n)) {
        close(cfd);
        return -1;
    }
    return cfd;
}

static int
ws_client_connect(const char* host_port)
{
    char host[128] = {0};
    int  port = 0;
    if (!ws_parse_host_port(host_port, host, sizeof(host), &port)) {
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (strcasecmp(host, "localhost") == 0) {
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    } else if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    unsigned char raw_key[16];
    if (RAND_bytes(raw_key, 16) != 1) {
        memset(raw_key, 0x42, 16);
    }
    unsigned char b64_key[32];
    int           kl = EVP_EncodeBlock(b64_key, raw_key, 16);
    b64_key[kl > 0 ? kl : 0] = '\0';
    char req[512];
    int  rn = snprintf(req,
                       sizeof(req),
                       "GET / HTTP/1.1\r\n"
                       "Host: %s:%d\r\n"
                       "Upgrade: websocket\r\n"
                       "Connection: Upgrade\r\n"
                       "Sec-WebSocket-Key: %s\r\n"
                       "Sec-WebSocket-Version: 13\r\n\r\n",
                       host,
                       port,
                       (const char*)b64_key);
    if (rn <= 0 || !ws_write_all(fd, (const uint8_t*)req, (size_t)rn)) {
        close(fd);
        return -1;
    }
    char   resp[4096];
    size_t rlen = 0;
    while (rlen + 1 < sizeof(resp)) {
        ssize_t r = read(fd, resp + rlen, sizeof(resp) - 1 - rlen);
        if (r <= 0) {
            close(fd);
            return -1;
        }
        rlen += (size_t)r;
        resp[rlen] = '\0';
        if (strstr(resp, "\r\n\r\n") != NULL) break;
    }
    if (!strstr(resp, " 101 ")) {
        close(fd);
        return -1;
    }
    return fd;
}

static int
ws_send_json_masked(int fd, const csilk_json_t* obj)
{
    size_t len = 0;
    char*  s = csilk_json_serialize(obj, &len);
    if (!s) return -1;
    int rc = ws_send_frame(fd, 0x01U, (const uint8_t*)s, len, true);
    free(s);
    return rc;
}

static int
remote_ws_turn(int ws_fd, int* seq, const char* model, const char* prompt, bool json_out, char** out_last_msg)
{
    if (out_last_msg) *out_last_msg = NULL;
    csilk_json_t* treq = csilk_json_object();
    csilk_json_add_string(treq, "jsonrpc", "2.0");
    csilk_json_add_int(treq, "id", ++(*seq));
    csilk_json_add_string(treq, "method", "turn/start");
    csilk_json_t* tp = csilk_json_object();
    csilk_json_add_string(tp, "prompt", prompt ? prompt : "");
    if (model && model[0]) csilk_json_add_string(tp, "model", model);
    csilk_json_add_object(treq, "params", tp);
    int src = ws_send_json_masked(ws_fd, treq);
    csilk_json_free(treq);
    if (src != 0) return 1;

    char*  acc = NULL;
    size_t acc_len = 0;
    int    exit_rc = 0;
    for (;;) {
        char*  line = NULL;
        size_t llen = 0;
        int    rr = app_srv_ws_read_text(ws_fd, &line, &llen);
        if (rr <= 0) break;
        csilk_json_t* msg = csilk_json_parse(line);
        if (!msg) {
            free(line);
            continue;
        }
        const char*         m = csilk_json_get_string(msg, "method");
        const csilk_json_t* p = csilk_json_get(msg, "params");
        if (m && strcmp(m, "turn/delta") == 0 && p) {
            const char* c = csilk_json_get_string(p, "content");
            if (c && c[0]) {
                size_t cl = strlen(c);
                char*  nb = (char*)realloc(acc, acc_len + cl + 1);
                if (nb) {
                    acc = nb;
                    memcpy(acc + acc_len, c, cl);
                    acc_len += cl;
                    acc[acc_len] = '\0';
                }
                if (!json_out) {
                    fputs(c, stdout);
                    fflush(stdout);
                }
            }
        } else if (m && json_out) {
            printf("%s\n", line);
            fflush(stdout);
        }
        free(line);
        if (m && strcmp(m, "turn/error") == 0) {
            exit_rc = 1;
            const char* em = p ? csilk_json_get_string(p, "message") : NULL;
            if (!json_out && em) fprintf(stderr, "Error: %s\n", em);
            csilk_json_free(msg);
            break;
        }
        if (m && strcmp(m, "turn/done") == 0) {
            if (!json_out) {
                fputs("\n", stdout);
                fflush(stdout);
            }
            csilk_json_free(msg);
            break;
        }
        csilk_json_free(msg);
    }
    if (out_last_msg) {
        *out_last_msg = acc ? acc : strdup("");
    } else {
        free(acc);
    }
    return exit_rc;
}

void
app_srv_send_server_request(app_server_t* srv,
                            const char*   req_id,
                            const char*   method,
                            csilk_json_t* params)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    csilk_json_add_string(msg, "id", req_id ? req_id : "req_0");
    csilk_json_add_string(msg, "method", method ? method : "");
    csilk_json_add_object(msg, "params", params ? params : csilk_json_object());
    size_t len = 0;
    char*  s = csilk_json_serialize(msg, &len);
    csilk_json_free(msg);
    if (!s) {
        return;
    }
    pthread_mutex_lock(&srv->stdout_lock);
    if (srv->transport_is_ws && srv->transport_write_fd > 0) {
        (void)app_srv_ws_send_text(srv->transport_write_fd, s, len);
    } else {
        int fd = (srv->transport_write_fd > 0) ? srv->transport_write_fd : STDOUT_FILENO;
        size_t off = 0;
        while (off < len) {
            ssize_t w = write(fd, s + off, len - off);
            if (w <= 0) break;
            off += (size_t)w;
        }
        ssize_t nl_w = write(fd, "\n", 1);
        (void)nl_w;
    }
    pthread_mutex_unlock(&srv->stdout_lock);
    free(s);
}

int
app_srv_listen_unix(const char* sock_path)
{
    if (!sock_path || !sock_path[0]) {
        return -1;
    }
    struct sockaddr_un addr;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "app-server: unix socket path too long: %s\n", sock_path);
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    (void)unlink(sock_path);
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "app-server: bind(%s) failed: %s\n", sock_path, strerror(errno));
        close(fd);
        return -1;
    }
    (void)chmod(sock_path, 0600);
    if (listen(fd, 4) != 0) {
        close(fd);
        (void)unlink(sock_path);
        return -1;
    }
    return fd;
}

static int
unix_connect(const char* sock_path)
{
    struct sockaddr_un addr;
    if (!sock_path || strlen(sock_path) >= sizeof(addr.sun_path)) {
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int
send_json_line_fd(int fd, const csilk_json_t* obj)
{
    size_t len = 0;
    char*  s = csilk_json_serialize(obj, &len);
    if (!s) {
        return -1;
    }
    size_t off = 0;
    int    rc = 0;
    while (off < len) {
        ssize_t w = write(fd, s + off, len - off);
        if (w <= 0) {
            rc = -1;
            break;
        }
        off += (size_t)w;
    }
    if (rc == 0 && write(fd, "\n", 1) != 1) {
        rc = -1;
    }
    free(s);
    return rc;
}

static int
remote_unix_turn(int         sock_fd,
                 int*        seq,
                 const char* model,
                 const char* prompt,
                 bool        json_out,
                 char**      out_last_msg)
{
    if (out_last_msg) *out_last_msg = NULL;
    csilk_json_t* treq = csilk_json_object();
    csilk_json_add_string(treq, "jsonrpc", "2.0");
    csilk_json_add_int(treq, "id", ++(*seq));
    csilk_json_add_string(treq, "method", "turn/start");
    csilk_json_t* tp = csilk_json_object();
    csilk_json_add_string(tp, "prompt", prompt ? prompt : "");
    if (model && model[0]) {
        csilk_json_add_string(tp, "model", model);
    }
    csilk_json_add_object(treq, "params", tp);
    if (send_json_line_fd(sock_fd, treq) != 0) {
        csilk_json_free(treq);
        return 1;
    }
    csilk_json_free(treq);

    FILE*  rfp = fdopen(dup(sock_fd), "r");
    if (!rfp) {
        return 1;
    }
    char*  line = NULL;
    size_t cap = 0;
    char*  acc = NULL;
    size_t acc_len = 0;
    int    exit_rc = 0;
    while (getline(&line, &cap, rfp) >= 0) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0) continue;
        csilk_json_t* msg = csilk_json_parse(line);
        if (!msg) continue;
        const char* m = csilk_json_get_string(msg, "method");
        const csilk_json_t* p = csilk_json_get(msg, "params");
        if (m && strcmp(m, "turn/delta") == 0 && p) {
            const char* c = csilk_json_get_string(p, "content");
            if (c && c[0]) {
                size_t cl = strlen(c);
                char* nb = (char*)realloc(acc, acc_len + cl + 1);
                if (nb) {
                    acc = nb;
                    memcpy(acc + acc_len, c, cl);
                    acc_len += cl;
                    acc[acc_len] = '\0';
                }
                if (!json_out) {
                    fputs(c, stdout);
                    fflush(stdout);
                }
            }
        } else if (m && json_out) {
            printf("%s\n", line);
            fflush(stdout);
        }
        if (m && strcmp(m, "turn/error") == 0) {
            exit_rc = 1;
            const char* em = p ? csilk_json_get_string(p, "message") : NULL;
            if (!json_out && em) fprintf(stderr, "Error: %s\n", em);
            csilk_json_free(msg);
            break;
        }
        if (m && strcmp(m, "turn/done") == 0) {
            if (!json_out) {
                fputs("\n", stdout);
                fflush(stdout);
            }
            csilk_json_free(msg);
            break;
        }
        csilk_json_free(msg);
    }
    free(line);
    fclose(rfp);
    if (out_last_msg) {
        *out_last_msg = acc ? acc : strdup("");
    } else {
        free(acc);
    }
    return exit_rc;
}

typedef struct {
    bool   json_out;
    char*  acc;
    size_t acc_len;
} sse_cli_ctx_t;

static size_t
sse_cli_write_cb(void* ptr, size_t size, size_t nmemb, void* udata)
{
    size_t         total = size * nmemb;
    sse_cli_ctx_t* ctx = (sse_cli_ctx_t*)udata;
    char*          buf = (char*)malloc(total + 1);
    if (!buf) return 0;
    memcpy(buf, ptr, total);
    buf[total] = '\0';
    if (ctx->json_out) {
        fputs(buf, stdout);
        fflush(stdout);
    } else {
        const char* p = buf;
        while (*p) {
            const char* nl = strchr(p, '\n');
            size_t llen = nl ? (size_t)(nl - p) : strlen(p);
            if (llen > 5 && strncmp(p, "data:", 5) == 0) {
                const char* d = p + 5;
                while (*d == ' ') d++;
                size_t dlen = (size_t)((p + llen) - d);
                char* tmp = (char*)malloc(dlen + 1);
                if (tmp) {
                    memcpy(tmp, d, dlen);
                    tmp[dlen] = '\0';
                    csilk_json_t* j = csilk_json_parse(tmp);
                    free(tmp);
                    const char* content = j ? csilk_json_get_string(j, "content") : NULL;
                    if (content && content[0]) {
                        fputs(content, stdout);
                        fflush(stdout);
                        size_t cl = strlen(content);
                        char* nb = (char*)realloc(ctx->acc, ctx->acc_len + cl + 1);
                        if (nb) {
                            ctx->acc = nb;
                            memcpy(ctx->acc + ctx->acc_len, content, cl);
                            ctx->acc_len += cl;
                            ctx->acc[ctx->acc_len] = '\0';
                        }
                    }
                    csilk_json_free(j);
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
    }
    free(buf);
    return total;
}

static int
remote_http_turn(const char* base_url,
                 const char* token_env,
                 const char* model,
                 const char* prompt,
                 bool        json_out,
                 char**      out_last_msg)
{
    CURL* curl = curl_easy_init();
    if (!curl) return 1;
    char url[1024];
    size_t bl = strlen(base_url);
    while (bl > 0 && base_url[bl - 1] == '/') bl--;
    snprintf(url, sizeof(url), "%.*s/api/ai/chat/stream", (int)bl, base_url);

    csilk_json_t* body = csilk_json_object();
    csilk_json_add_string(body, "prompt", prompt ? prompt : "");
    if (model && model[0]) csilk_json_add_string(body, "model", model);
    char* bstr = csilk_json_serialize(body, NULL);
    csilk_json_free(body);

    struct curl_slist* hdrs = NULL;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    hdrs = curl_slist_append(hdrs, "Accept: text/event-stream");
    const char* env_name = (token_env && token_env[0]) ? token_env : "PICO_AGENT_TOKEN";
    const char* tok = getenv(env_name);
    if (tok && tok[0] && !strpbrk(tok, "\r\n")) {
        char ah[1024];
        snprintf(ah, sizeof(ah), "Authorization: Bearer %s", tok);
        hdrs = curl_slist_append(hdrs, ah);
    }

    sse_cli_ctx_t ctx = {.json_out = json_out, .acc = NULL, .acc_len = 0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, bstr ? bstr : "{}");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, sse_cli_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 120000L);
    CURLcode rc = curl_easy_perform(curl);
    long     code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    free(bstr);
    if (!json_out && rc == CURLE_OK) {
        fputs("\n", stdout);
        fflush(stdout);
    }
    if (out_last_msg) {
        *out_last_msg = ctx.acc ? ctx.acc : strdup("");
    } else {
        free(ctx.acc);
    }
    return (rc == CURLE_OK && code >= 200 && code < 300) ? 0 : 1;
}

int
pico_remote_run_exec(const char* remote_url,
                     const char* token_env,
                     const char* model,
                     const char* prompt,
                     bool        json_out,
                     const char* output_last_msg)
{
    if (!remote_url || !remote_url[0]) {
        fprintf(stderr, "Error: --remote address is empty\n");
        return 1;
    }
    char* last_msg = NULL;
    int   rc = 1;
    if (strncmp(remote_url, "unix://", 7) == 0) {
        int fd = unix_connect(remote_url + 7);
        if (fd < 0) {
            fprintf(stderr, "Error: failed to connect to remote unix socket %s\n", remote_url + 7);
            return 1;
        }
        int seq = 0;
        csilk_json_t* init_req = csilk_json_object();
        csilk_json_add_string(init_req, "jsonrpc", "2.0");
        csilk_json_add_int(init_req, "id", ++seq);
        csilk_json_add_string(init_req, "method", "initialize");
        csilk_json_add_object(init_req, "params", csilk_json_object());
        (void)send_json_line_fd(fd, init_req);
        csilk_json_free(init_req);
        rc = remote_unix_turn(fd, &seq, model, prompt, json_out, &last_msg);
        close(fd);
    } else if (strncmp(remote_url, "ws://", 5) == 0) {
        int fd = ws_client_connect(remote_url + 5);
        if (fd < 0) {
            fprintf(stderr, "Error: failed to connect to remote WebSocket %s\n", remote_url);
            return 1;
        }
        int seq = 0;
        csilk_json_t* init_req = csilk_json_object();
        csilk_json_add_string(init_req, "jsonrpc", "2.0");
        csilk_json_add_int(init_req, "id", ++seq);
        csilk_json_add_string(init_req, "method", "initialize");
        csilk_json_add_object(init_req, "params", csilk_json_object());
        (void)ws_send_json_masked(fd, init_req);
        csilk_json_free(init_req);
        rc = remote_ws_turn(fd, &seq, model, prompt, json_out, &last_msg);
        (void)ws_send_frame(fd, 0x08U, NULL, 0, true);
        close(fd);
    } else if (strncmp(remote_url, "http://", 7) == 0 || strncmp(remote_url, "https://", 8) == 0) {
        rc = remote_http_turn(remote_url, token_env, model, prompt, json_out, &last_msg);
    } else {
        fprintf(stderr, "Error: unsupported --remote scheme (use unix://, ws://, http://, or https://): %s\n", remote_url);
        return 1;
    }
    if (output_last_msg && output_last_msg[0] && last_msg) {
        (void)coding_cli_write_output_file_atomic(output_last_msg, last_msg);
    }
    free(last_msg);
    return rc;
}

int
pico_remote_run_repl(const char* remote_url,
                     const char* token_env,
                     const char* model,
                     const char* initial_prompt)
{
    if (initial_prompt && initial_prompt[0]) {
        return pico_remote_run_exec(remote_url, token_env, model, initial_prompt, false, NULL);
    }
    fprintf(stdout, "Connected to remote %s (type /exit to quit)\n", remote_url);
    char*  line = NULL;
    size_t cap = 0;
    while (fprintf(stdout, "> ") >= 0 && fflush(stdout) == 0 && getline(&line, &cap, stdin) >= 0) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0) continue;
        if (strcmp(line, "/exit") == 0 || strcmp(line, "/quit") == 0) break;
        (void)pico_remote_run_exec(remote_url, token_env, model, line, false, NULL);
    }
    free(line);
    return 0;
}
