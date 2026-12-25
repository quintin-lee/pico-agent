#include "cli/app_server/app_server_transport_priv.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

int
app_server_transport_priv_ws_client_connect(const char* host_port, const char* token_env)
{
    char host[128] = {0};
    int  port = 0;
    if (!app_server_transport_priv_ws_parse_host_port(host_port, host, sizeof(host), &port)) {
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
    char        auth_hdr[560] = {0};
    const char* tok = (token_env && token_env[0]) ? getenv(token_env) : NULL;
    if (tok && tok[0]) {
        if (strpbrk(tok, "\r\n") != NULL) {
            close(fd);
            return -1;
        }
        snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s\r\n", tok);
    }
    char req[1152];
    int  rn = snprintf(req,
                       sizeof(req),
                       "GET / HTTP/1.1\r\n"
                       "Host: %s:%d\r\n"
                       "Upgrade: websocket\r\n"
                       "Connection: Upgrade\r\n"
                       "Sec-WebSocket-Key: %s\r\n"
                       "Sec-WebSocket-Version: 13\r\n"
                       "%s\r\n",
                       host,
                       port,
                       (const char*)b64_key,
                       auth_hdr);
    if (rn <= 0 || !app_server_transport_priv_ws_write_all(fd, (const uint8_t*)req, (size_t)rn)) {
        close(fd);
        return -1;
    }
    char   resp[4096];
    size_t rlen = 0;
    while (rlen + 1 < sizeof(resp)) {
        ssize_t r = read(fd, resp + rlen, sizeof(resp) - 1 - rlen);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (r == 0) {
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
    {
        char combined[256];
        snprintf(combined, sizeof(combined), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", (const char*)b64_key);
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int  dlen = 0;
        unsigned char exp_b64[64] = {0};
        if (EVP_Digest(combined, strlen(combined), digest, &dlen, EVP_sha1(), NULL) != 1 || dlen != 20 ||
            EVP_EncodeBlock(exp_b64, digest, (int)dlen) <= 0 ||
            strcasestr(resp, (const char*)exp_b64) == NULL) {
            close(fd);
            return -1;
        }
    }
    return fd;
}

int
app_server_transport_priv_ws_send_json_masked(int fd, const csilk_json_t* obj)
{
    size_t len = 0;
    char*  s = csilk_json_serialize(obj, &len);
    if (!s) return -1;
    int rc = app_server_transport_priv_ws_send_frame(fd, 0x01U, (const uint8_t*)s, len, true);
    free(s);
    return rc;
}

int
app_server_transport_priv_remote_ws_turn(int         ws_fd,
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
    if (model && model[0]) csilk_json_add_string(tp, "model", model);
    csilk_json_add_object(treq, "params", tp);
    int src = app_server_transport_priv_ws_send_json_masked(ws_fd, treq);
    csilk_json_free(treq);
    if (src != 0) return 1;

    char*  acc = NULL;
    size_t acc_len = 0;
    int    exit_rc = 0;
    for (;;) {
        char*  line = NULL;
        size_t llen = 0;
        int    rr = app_srv_ws_read_text(ws_fd, NULL, &line, &llen);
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
