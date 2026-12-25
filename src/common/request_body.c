/**
 * @file request_body.c
 * @brief Zero-intrusion encrypted request body adapter implementation for csilk
 */

#include "common/request_body.h"
#include <ctype.h>
#include <openssl/crypto.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void
mf_enc_ctx_free(void* raw)
{
    mf_enc_ctx_t* ctx = (mf_enc_ctx_t*)raw;
    if (!ctx) {
        return;
    }
    if (ctx->req_plain_body) {
        if (ctx->req_plain_len > 0) {
            OPENSSL_cleanse(ctx->req_plain_body, ctx->req_plain_len);
        }
        free(ctx->req_plain_body);
        ctx->req_plain_body = NULL;
    }
    OPENSSL_cleanse(ctx, sizeof(*ctx));
    free(ctx);
}

mf_enc_ctx_t*
mf_enc_ctx_get(csilk_ctx_t* c)
{
    if (!c) {
        return NULL;
    }
    return (mf_enc_ctx_t*)csilk_get(c, MF_ENC_CTX_KEY);
}

csilk_json_t*
mf_bind_json(csilk_ctx_t* c)
{
    if (!c) {
        return NULL;
    }
    mf_enc_ctx_t* enc = mf_enc_ctx_get(c);
    if (enc) {
        if (!enc->req_plain_body || enc->req_plain_len == 0) {
            return NULL;
        }
        return csilk_json_parse(enc->req_plain_body);
    }
    return csilk_bind_json(c);
}

const char*
mf_get_body(csilk_ctx_t* c, size_t* out_len)
{
    if (!c) {
        if (out_len) {
            *out_len = 0;
        }
        return NULL;
    }
    mf_enc_ctx_t* enc = mf_enc_ctx_get(c);
    if (enc && enc->req_plain_body) {
        if (out_len) {
            *out_len = enc->req_plain_len;
        }
        return enc->req_plain_body;
    }
    return csilk_ctx_get_body(c, out_len);
}

static const char*
find_ci_substr(const char* hay, size_t hay_len, const char* needle)
{
    size_t nlen = strlen(needle);
    if (nlen == 0 || hay_len < nlen) {
        return NULL;
    }
    for (size_t i = 0; i <= hay_len - nlen; i++) {
        if (strncasecmp(hay + i, needle, nlen) == 0) {
            return hay + i;
        }
    }
    return NULL;
}

static bool
extract_boundary(const char* ct, char* out, size_t out_cap)
{
    if (!ct || !ct[0] || !out || out_cap == 0) {
        return false;
    }
    const char* pos = find_ci_substr(ct, strlen(ct), "boundary=");
    if (!pos) {
        return false;
    }
    pos += strlen("boundary=");
    while (*pos == ' ' || *pos == '\t') {
        pos++;
    }
    bool quoted = (*pos == '"');
    if (quoted) {
        pos++;
    }
    size_t n = 0;
    while (*pos && n + 1 < out_cap) {
        if (quoted && *pos == '"') {
            break;
        }
        if (!quoted && (*pos == ';' || *pos == ' ' || *pos == '\t' || *pos == '\r' || *pos == '\n')) {
            break;
        }
        out[n++] = *pos++;
    }
    out[n] = '\0';
    return n > 0;
}

static void
extract_quoted_attr(const char* line, size_t line_len, const char* attr, char* out, size_t out_cap)
{
    out[0] = '\0';
    size_t      alen = strlen(attr);
    const char* cur = line;
    const char* line_end = line + line_len;
    const char* pos = NULL;
    while (cur < line_end) {
        const char* hit = find_ci_substr(cur, (size_t)(line_end - cur), attr);
        if (!hit) {
            break;
        }
        if (hit == line || hit[-1] == ';' || hit[-1] == ' ' || hit[-1] == '\t') {
            pos = hit;
            break;
        }
        cur = hit + alen;
    }
    if (!pos) {
        return;
    }
    pos += alen;
    if (pos >= line_end) {
        return;
    }
    bool quoted = (*pos == '"');
    if (quoted) {
        pos++;
    }
    size_t n = 0;
    while (pos < line_end && n + 1 < out_cap) {
        if (quoted && *pos == '"') {
            break;
        }
        if (!quoted && (*pos == ';' || *pos == '\r' || *pos == '\n')) {
            break;
        }
        out[n++] = *pos++;
    }
    out[n] = '\0';
}

int
mf_multipart_parse(csilk_ctx_t* c, csilk_multipart_handler_t handler)
{
    if (!c || !handler) {
        return -1;
    }
    mf_enc_ctx_t* enc = mf_enc_ctx_get(c);
    if (!enc) {
        csilk_multipart_parse(c, handler);
        return 0;
    }
    if (!enc->req_plain_body || enc->req_plain_len == 0) {
        return -1;
    }

    char boundary[128] = {0};
    if (!extract_boundary(enc->orig_content_type, boundary, sizeof(boundary))) {
        return -1;
    }

    char delim[132];
    int  dlen = snprintf(delim, sizeof(delim), "--%s", boundary);
    if (dlen <= 2 || (size_t)dlen >= sizeof(delim)) {
        return -1;
    }

    const char* body = enc->req_plain_body;
    const char* body_end = body + enc->req_plain_len;
    const char* cur = (const char*)memmem(body, (size_t)(body_end - body), delim, (size_t)dlen);
    if (!cur) {
        return -1;
    }

    while (cur) {
        cur += dlen;
        if (cur + 2 <= body_end && cur[0] == '-' && cur[1] == '-') {
            break;
        }
        if (cur + 2 <= body_end && cur[0] == '\r' && cur[1] == '\n') {
            cur += 2;
        } else if (cur < body_end && cur[0] == '\n') {
            cur += 1;
        } else {
            break;
        }

        const char* hdr_end = (const char*)memmem(cur, (size_t)(body_end - cur), "\r\n\r\n", 4);
        size_t      sep_len = 4;
        if (!hdr_end) {
            hdr_end = (const char*)memmem(cur, (size_t)(body_end - cur), "\n\n", 2);
            sep_len = 2;
        }
        if (!hdr_end) {
            break;
        }

        const char* part_data = hdr_end + sep_len;
        const char* next_delim =
            (const char*)memmem(part_data, (size_t)(body_end - part_data), delim, (size_t)dlen);
        if (!next_delim) {
            break;
        }

        size_t data_len = (size_t)(next_delim - part_data);
        if (data_len >= 2 && part_data[data_len - 2] == '\r' && part_data[data_len - 1] == '\n') {
            data_len -= 2;
        } else if (data_len >= 1 && part_data[data_len - 1] == '\n') {
            data_len -= 1;
        }

        csilk_multipart_part_t part;
        memset(&part, 0, sizeof(part));
        part.ctx = c;
        part.data = (uint8_t*)part_data;
        part.data_len = data_len;

        const char* line = cur;
        while (line < hdr_end) {
            const char* nl = (const char*)memchr(line, '\n', (size_t)(hdr_end - line));
            const char* line_end = nl ? nl : hdr_end;
            size_t      llen = (size_t)(line_end - line);
            if (llen > 0 && line[llen - 1] == '\r') {
                llen--;
            }
            if (find_ci_substr(line, llen, "Content-Disposition:") == line) {
                extract_quoted_attr(line, llen, "name=", part.name, sizeof(part.name));
                extract_quoted_attr(line, llen, "filename=", part.filename, sizeof(part.filename));
            } else if (find_ci_substr(line, llen, "Content-Type:") == line) {
                const char* val = line + strlen("Content-Type:");
                const char* lend = line + llen;
                while (val < lend && (*val == ' ' || *val == '\t')) {
                    val++;
                }
                size_t vlen = (size_t)(lend - val);
                if (vlen >= sizeof(part.content_type)) {
                    vlen = sizeof(part.content_type) - 1;
                }
                memcpy(part.content_type, val, vlen);
                part.content_type[vlen] = '\0';
            }
            line = nl ? (nl + 1) : hdr_end;
        }

        handler(&part);
        cur = next_delim;
    }

    return 0;
}
