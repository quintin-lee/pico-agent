#include "common/sse.h"
#include "common/sse_async.h"
#include "common/request_body.h"
#include "csilk/core/primitives/codec.h"
#include "interfaces/http/middlewares/payload_crypto_middleware.h"
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int
mf_sse_init(csilk_ctx_t* c)
{
    if (!c) {
        return -1;
    }
    if (mf_sse_async_is_bound(c)) {
        return 1;
    }

    csilk_status(c, CSILK_STATUS_OK);
    csilk_ctx_set_header(c, "Content-Type", "text/event-stream");
    csilk_ctx_set_header(c, "Cache-Control", "no-cache");
    csilk_ctx_set_header(c, "X-Accel-Buffering", "no");
    /* Mark the connection as SSE so csilk keeps it alive past the handler
     * return (post-response skips the keep-alive read restart for is_sse
     * connections) and the terminal chunk does not close the stream while an
     * async worker is still producing frames. Without this the worker's
     * frames are dispatched to an already-closed connection. */
    csilk_ctx_set_sse(c, 1);

    mf_enc_ctx_t* enc = mf_enc_ctx_get(c);
    if (enc) {
        enc->sse_active = true;
        enc->sse_seq = 0;
        csilk_ctx_set_header(c, "X-Enc-Version", "1");
    }

    /* Force short-connection teardown: ensure the synchronous handler's final csilk_response_end() emits
       "0\r\n\r\n" and then immediately switches to CSILK_CONN_CLOSING, both to avoid a second send by
       _csilk_dispatch_request and to prevent clients from reusing a keep-alive pool handle that stopped reading. */
    csilk_ctx_set_request_header(c, "Connection", "close");

    return csilk_response_write(c, (const uint8_t*)"", 0);
}

static int
mf_sse_send_encrypted(csilk_ctx_t* c, mf_enc_ctx_t* enc, const char* event, const char* data)
{
    csilk_json_t* inner = csilk_json_object();
    if (!inner) {
        return -1;
    }
    csilk_json_add_string(inner, "event", (event && event[0]) ? event : "delta");
    if (data && data[0]) {
        csilk_json_t* parsed = csilk_json_parse(data);
        if (parsed) {
            csilk_json_add_object(inner, "data", parsed);
        } else {
            csilk_json_add_string(inner, "data", data);
        }
    } else {
        csilk_json_add_object(inner, "data", csilk_json_object());
    }

    char* inner_json = csilk_json_serialize(inner, NULL);
    csilk_json_free(inner);
    if (!inner_json) {
        return -1;
    }

    size_t plain_len = strlen(inner_json);
    uint8_t iv[12];
    if (RAND_bytes(iv, sizeof(iv)) != 1) {
        OPENSSL_cleanse(inner_json, plain_len);
        free(inner_json);
        return -1;
    }

    uint64_t seq = ++enc->sse_seq;
    char     aad[512];
    int      aad_len = snprintf(aad,
                                sizeof(aad),
                                "v1|sse|%s|%s|%s|%s|%llu",
                                enc->method,
                                enc->path,
                                enc->ts_str,
                                enc->nonce,
                                (unsigned long long)seq);
    if (aad_len <= 0 || (size_t)aad_len >= sizeof(aad)) {
        OPENSSL_cleanse(inner_json, plain_len);
        free(inner_json);
        return -1;
    }

    uint8_t* ct_buf = (uint8_t*)malloc(plain_len + 16);
    if (!ct_buf) {
        OPENSSL_cleanse(inner_json, plain_len);
        free(inner_json);
        return -1;
    }
    size_t ct_len = 0;
    int    erc = mf_aes_gcm_encrypt(enc->dek,
                                    iv,
                                    (const uint8_t*)aad,
                                    (size_t)aad_len,
                                    (const uint8_t*)inner_json,
                                    plain_len,
                                    ct_buf,
                                    &ct_len);
    OPENSSL_cleanse(inner_json, plain_len);
    free(inner_json);
    if (erc != 0) {
        free(ct_buf);
        return -1;
    }

    char   iv_b64[32];
    size_t ct_b64_cap = ((ct_len + 2) / 3) * 4 + 1;
    char*  ct_b64 = (char*)malloc(ct_b64_cap);
    if (!ct_b64) {
        free(ct_buf);
        return -1;
    }
    csilk_base64url_encode(iv, sizeof(iv), iv_b64);
    csilk_base64url_encode(ct_buf, ct_len, ct_b64);
    free(ct_buf);

    size_t frame_cap = strlen(ct_b64) + 128;
    char*  frame = (char*)malloc(frame_cap);
    if (!frame) {
        free(ct_b64);
        return -1;
    }
    int flen = snprintf(frame,
                        frame_cap,
                        "event: enc\ndata: {\"seq\":%llu,\"iv\":\"%s\",\"ct\":\"%s\"}\n\n",
                        (unsigned long long)seq,
                        iv_b64,
                        ct_b64);
    free(ct_b64);
    if (flen <= 0 || (size_t)flen >= frame_cap) {
        free(frame);
        return -1;
    }

    int rc = csilk_response_write(c, (const uint8_t*)frame, (size_t)flen);
    free(frame);
    return rc;
}

int
mf_sse_send(csilk_ctx_t* c, const char* event, const char* data)
{
    if (mf_sse_async_is_bound(c)) {
        return mf_sse_async_send(c, event, data);
    }
    if (!c || csilk_ctx_is_closed(c)) {
        return -1;
    }

    if (!event && !data) {
        static const char keepalive[] = ": keepalive\n\n";
        return csilk_response_write(c, (const uint8_t*)keepalive, sizeof(keepalive) - 1);
    }

    mf_enc_ctx_t* enc = mf_enc_ctx_get(c);
    if (enc && enc->sse_active) {
        return mf_sse_send_encrypted(c, enc, event, data);
    }

    size_t ev_len = event ? strlen(event) : 0;
    size_t data_len = data ? strlen(data) : 0;
    size_t nl_count = 0;
    if (data) {
        for (const char* p = data; *p; p++) {
            if (*p == '\n') {
                nl_count++;
            }
        }
    }
    size_t need = ev_len + data_len + (nl_count * 6) + 32;

    char  stack_buf[4096];
    char* buf = stack_buf;
    if (need > sizeof(stack_buf)) {
        buf = (char*)malloc(need);
        if (!buf) {
            return -1;
        }
    }

    int pos = 0;
    if (event) {
        pos += snprintf(buf + pos, need - (size_t)pos, "event: %s\n", event);
    }
    if (data) {
        const char* p = data;
        while (true) {
            const char* nl = strchr(p, '\n');
            size_t      llen = nl ? (size_t)(nl - p) : strlen(p);
            if (llen > 0 && p[llen - 1] == '\r') {
                llen--;
            }
            pos += snprintf(buf + pos, need - (size_t)pos, "data: %.*s\n", (int)llen, p);
            if (!nl) {
                break;
            }
            p = nl + 1;
        }
    }
    pos += snprintf(buf + pos, need - (size_t)pos, "\n");

    int rc = csilk_response_write(c, (const uint8_t*)buf, (size_t)pos);
    if (buf != stack_buf) {
        free(buf);
    }
    return rc;
}

void
mf_sse_end(csilk_ctx_t* c)
{
    if (!c) {
        return;
    }
    if (mf_sse_async_is_bound(c)) {
        mf_sse_async_end(c);
        return;
    }
    csilk_response_end(c);
}
