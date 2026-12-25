#include "cli/app_server/app_server_transport_priv.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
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

bool
app_server_transport_priv_ws_write_all(int fd, const uint8_t* buf, size_t n)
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

int
app_server_transport_priv_ws_send_frame(int            fd,
                                        uint8_t        opcode,
                                        const uint8_t* payload,
                                        size_t         len,
                                        bool           mask_frame)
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
    if (!app_server_transport_priv_ws_write_all(fd, hdr, hlen)) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    if (!mask_frame) {
        return app_server_transport_priv_ws_write_all(fd, payload, len) ? 0 : -1;
    }
    uint8_t* masked = (uint8_t*)malloc(len);
    if (!masked) {
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        masked[i] = payload[i] ^ mask[i & 3U];
    }
    bool ok = app_server_transport_priv_ws_write_all(fd, masked, len);
    free(masked);
    return ok ? 0 : -1;
}

int
app_srv_ws_send_text(int fd, const char* data, size_t len)
{
    if (fd < 0) return -1;
    return app_server_transport_priv_ws_send_frame(fd, 0x01U, (const uint8_t*)(data ? data : ""), len, false);
}

static bool
ws_write_all_locked(int fd, pthread_mutex_t* lock, uint8_t opcode, const uint8_t* payload, size_t len)
{
    if (lock) pthread_mutex_lock(lock);
    int rc = app_server_transport_priv_ws_send_frame(fd, opcode, payload, len, false);
    if (lock) pthread_mutex_unlock(lock);
    return rc == 0;
}

int
app_srv_ws_read_text(int fd, pthread_mutex_t* write_lock, char** out_buf, size_t* out_len)
{
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;
    if (fd < 0) return -1;

    static const uint64_t MAX_WS_MSG = 4ULL * 1024ULL * 1024ULL;
    uint8_t*              frag_buf = NULL;
    size_t                frag_len = 0;
    bool                  in_frag = false;

    for (;;) {
        uint8_t hdr2[2];
        if (!ws_read_exact(fd, hdr2, 2)) {
            free(frag_buf);
            return 0;
        }
        bool     fin = (hdr2[0] & 0x80U) != 0;
        uint8_t  opcode = hdr2[0] & 0x0FU;
        bool     masked = (hdr2[1] & 0x80U) != 0;
        uint64_t plen = (uint64_t)(hdr2[1] & 0x7FU);
        if (plen == 126) {
            uint8_t ext[2];
            if (!ws_read_exact(fd, ext, 2)) { free(frag_buf); return -1; }
            plen = ((uint64_t)ext[0] << 8) | (uint64_t)ext[1];
        } else if (plen == 127) {
            uint8_t ext[8];
            if (!ws_read_exact(fd, ext, 8)) { free(frag_buf); return -1; }
            plen = 0;
            for (int i = 0; i < 8; i++) {
                plen = (plen << 8) | (uint64_t)ext[i];
            }
        }
        if (plen > MAX_WS_MSG || frag_len + plen > MAX_WS_MSG) {
            free(frag_buf);
            return -1;
        }
        uint8_t mask[4] = {0, 0, 0, 0};
        if (masked && !ws_read_exact(fd, mask, 4)) {
            free(frag_buf);
            return -1;
        }
        uint8_t* payload = (uint8_t*)malloc((size_t)plen + 1);
        if (!payload) {
            free(frag_buf);
            return -1;
        }
        if (plen > 0 && !ws_read_exact(fd, payload, (size_t)plen)) {
            free(payload);
            free(frag_buf);
            return -1;
        }
        if (masked) {
            for (size_t i = 0; i < (size_t)plen; i++) {
                payload[i] ^= mask[i & 3U];
            }
        }
        payload[plen] = '\0';

        if (opcode == 0x08U) {
            (void)ws_write_all_locked(fd, write_lock, 0x08U, NULL, 0);
            free(payload); free(frag_buf);
            return 0;
        }
        if (opcode == 0x09U) {
            (void)ws_write_all_locked(fd, write_lock, 0x0AU, payload, (size_t)plen);
            free(payload);
            continue;
        }
        if (opcode == 0x0AU) { free(payload); continue; }
        if (opcode == 0x01U || opcode == 0x02U) {
            free(frag_buf);
            frag_buf = payload;
            frag_len = (size_t)plen;
            in_frag = !fin;
            if (fin) {
                if (out_buf) *out_buf = (char*)frag_buf; else free(frag_buf);
                if (out_len) *out_len = frag_len;
                return 1;
            }
            continue;
        }
        if (opcode == 0x00U && in_frag) {
            uint8_t* nb = (uint8_t*)realloc(frag_buf, frag_len + (size_t)plen + 1);
            if (!nb) { free(payload); free(frag_buf); return -1; }
            frag_buf = nb;
            if (plen > 0) memcpy(frag_buf + frag_len, payload, (size_t)plen);
            frag_len += (size_t)plen;
            frag_buf[frag_len] = '\0';
            free(payload);
            if (fin) {
                if (out_buf) *out_buf = (char*)frag_buf; else free(frag_buf);
                if (out_len) *out_len = frag_len;
                return 1;
            }
            continue;
        }
        free(payload);
    }
}

bool
app_server_transport_priv_ws_parse_host_port(const char* host_port,
                                             char*       out_host,
                                             size_t      hcap,
                                             int*        out_port)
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
    if (!app_server_transport_priv_ws_parse_host_port(host_port, host, sizeof(host), &port)) {
        fprintf(stderr, "app-server: invalid ws:// address: %s\n", host_port ? host_port : "");
        return -1;
    }
    bool is_loopback = (strcmp(host, "127.0.0.1") == 0 || strcasecmp(host, "localhost") == 0);
    if (!is_loopback) {
        const char* allow = getenv("PICO_AGENT_ALLOW_REMOTE_WS");
        const char* tok = getenv("PICO_AGENT_WS_TOKEN");
        if (!(allow && strcmp(allow, "1") == 0)) {
            fprintf(stderr,
                    "app-server: refusing non-loopback ws:// bind (%s); set PICO_AGENT_ALLOW_REMOTE_WS=1 to override\n",
                    host);
            return -1;
        }
        if (!tok || !tok[0]) {
            fprintf(stderr,
                    "app-server: refusing non-loopback ws:// bind without PICO_AGENT_WS_TOKEN\n");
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

static bool
ws_find_hdr_val(const char* req, const char* name, char* out, size_t cap)
{
    size_t nlen = strlen(name);
    for (const char* p = req; *p; ) {
        if (strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char* v = p + nlen + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t len = 0;
            while (*v && *v != '\r' && *v != '\n' && len + 1 < cap) out[len++] = *v++;
            while (len > 0 && (out[len - 1] == ' ' || out[len - 1] == '\t')) len--;
            out[len] = '\0';
            return true;
        }
        const char* nl = strstr(p, "\r\n");
        if (!nl) break;
        p = nl + 2;
    }
    return false;
}

static bool
ws_origin_allowed(const char* origin)
{
    if (!origin || !origin[0]) return false;
    const char* allowed = getenv("PICO_AGENT_WS_ALLOWED_ORIGINS");
    if (!allowed || !allowed[0]) return false;
    size_t olen = strlen(origin);
    const char* p = allowed;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        const char* end = p;
        while (*end && *end != ',') end++;
        size_t tlen = (size_t)(end - p);
        while (tlen > 0 && p[tlen - 1] == ' ') tlen--;
        if (tlen == olen && strncasecmp(p, origin, olen) == 0) return true;
        p = end;
    }
    return false;
}

int
app_srv_ws_accept_handshake(int listen_fd)
{
    int cfd = accept(listen_fd, NULL, NULL);
    if (cfd < 0) return -1;
    struct timeval tv = {.tv_sec = 10, .tv_usec = 0};
    (void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char   req[8192];
    size_t rlen = 0;
    bool   got_eoh = false;
    while (rlen + 1 < sizeof(req)) {
        ssize_t r = read(cfd, req + rlen, sizeof(req) - 1 - rlen);
        if (r < 0) { if (errno == EINTR) continue; close(cfd); return -1; }
        if (r == 0) { close(cfd); return -1; }
        rlen += (size_t)r;
        req[rlen] = '\0';
        if (strstr(req, "\r\n\r\n") != NULL) { got_eoh = true; break; }
    }
    struct timeval zero_tv = {.tv_sec = 0, .tv_usec = 0};
    (void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &zero_tv, sizeof(zero_tv));
    if (!got_eoh) {
        const char* big = "HTTP/1.1 431 Request Header Fields Too Large\r\nContent-Length: 0\r\n\r\n";
        (void)app_server_transport_priv_ws_write_all(cfd, (const uint8_t*)big, strlen(big));
        close(cfd);
        return -1;
    }

    char upgrade[64] = {0}, key[160] = {0}, origin[256] = {0};
    if (!ws_find_hdr_val(req, "Upgrade", upgrade, sizeof(upgrade)) ||
        strcasecmp(upgrade, "websocket") != 0 ||
        !ws_find_hdr_val(req, "Sec-WebSocket-Key", key, sizeof(key)) || !key[0]) {
        const char* bad = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
        (void)app_server_transport_priv_ws_write_all(cfd, (const uint8_t*)bad, strlen(bad));
        close(cfd);
        return -1;
    }
    if (ws_find_hdr_val(req, "Origin", origin, sizeof(origin)) && !ws_origin_allowed(origin)) {
        const char* forb = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n";
        (void)app_server_transport_priv_ws_write_all(cfd, (const uint8_t*)forb, strlen(forb));
        close(cfd);
        return -1;
    }
    const char* req_tok = getenv("PICO_AGENT_WS_TOKEN");
    if (req_tok && req_tok[0]) {
        char auth[512] = {0}, xtok[512] = {0};
        const char* cand = NULL;
        if (ws_find_hdr_val(req, "Authorization", auth, sizeof(auth)) &&
            strncasecmp(auth, "Bearer ", 7) == 0) {
            cand = auth + 7;
        } else if (ws_find_hdr_val(req, "X-Pico-Token", xtok, sizeof(xtok))) {
            cand = xtok;
        }
        size_t tlen = strlen(req_tok);
        if (!cand || strlen(cand) != tlen || CRYPTO_memcmp(cand, req_tok, tlen) != 0) {
            const char* unauth = "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n";
            (void)app_server_transport_priv_ws_write_all(cfd, (const uint8_t*)unauth, strlen(unauth));
            close(cfd);
            return -1;
        }
    }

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
    if (n <= 0 || !app_server_transport_priv_ws_write_all(cfd, (const uint8_t*)resp, (size_t)n)) {
        close(cfd);
        return -1;
    }
    return cfd;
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
            if (w < 0) { if (errno == EINTR) continue; break; }
            if (w == 0) break;
            off += (size_t)w;
        }
        ssize_t nl_w;
        do { nl_w = write(fd, "\n", 1); } while (nl_w < 0 && errno == EINTR);
        (void)nl_w;
    }
    pthread_mutex_unlock(&srv->stdout_lock);
    free(s);
}
