#include "services/ai/coding/context/coding_file_encoding.h"

#include <errno.h>
#include <iconv.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

const char*
coding_file_encoding_name(coding_file_encoding_t enc)
{
    switch (enc) {
    case CODING_FILE_ENCODING_UTF8:
        return "utf-8";
    case CODING_FILE_ENCODING_UTF8_BOM:
        return "utf-8-bom";
    case CODING_FILE_ENCODING_GBK:
        return "gbk";
    case CODING_FILE_ENCODING_GB18030:
        return "gb18030";
    case CODING_FILE_ENCODING_UTF16LE:
        return "utf-16le";
    case CODING_FILE_ENCODING_UTF16BE:
        return "utf-16be";
    default:
        return "unknown";
    }
}

static void set_error(char* err, size_t err_cap, const char* msg);

coding_file_encoding_load_status_t
coding_file_encoding_load_file(const char*             path,
                               size_t                  max_bytes,
                               coding_file_encoding_t* out_enc,
                               char**                  out_utf8,
                               size_t*                 out_len,
                               char*                   err,
                               size_t                  err_cap)
{
    if (out_enc) {
        *out_enc = CODING_FILE_ENCODING_UTF8;
    }
    if (out_utf8) {
        *out_utf8 = NULL;
    }
    if (out_len) {
        *out_len = 0;
    }
    FILE* fp = path ? fopen(path, "rb") : NULL;
    if (!fp) {
        set_error(err, err_cap, "failed to open file");
        return CODING_FILE_ENCODING_LOAD_READ_ERROR;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode)) {
        fclose(fp);
        set_error(err, err_cap, "target is not a readable regular file");
        return CODING_FILE_ENCODING_LOAD_READ_ERROR;
    }
    size_t sz = (size_t)st.st_size;
    if (max_bytes > 0 && sz > max_bytes) {
        fclose(fp);
        set_error(err, err_cap, "file exceeds size limit");
        return CODING_FILE_ENCODING_LOAD_READ_ERROR;
    }
    char* raw = (char*)malloc(sz + 1);
    if (!raw) {
        fclose(fp);
        set_error(err, err_cap, "out of memory reading file");
        return CODING_FILE_ENCODING_LOAD_READ_ERROR;
    }
    size_t n = (sz > 0) ? fread(raw, 1, sz, fp) : 0;
    fclose(fp);
    raw[n] = '\0';
    bool ok = coding_file_encoding_decode(
        raw, n, out_enc, out_utf8, out_len, err, err_cap);
    free(raw);
    return ok ? CODING_FILE_ENCODING_LOAD_OK : CODING_FILE_ENCODING_LOAD_DECODE_ERROR;
}

static void
set_error(char* err, size_t err_cap, const char* msg)
{
    if (err && err_cap > 0) {
        snprintf(err, err_cap, "%s", msg ? msg : "file encoding error");
    }
}

static bool
utf8_valid(const unsigned char* s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        unsigned char c = s[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t need = 0;
        uint32_t cp = 0;
        if (c >= 0xC2 && c <= 0xDF) {
            need = 2;
            cp = c & 0x1F;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 3;
            cp = c & 0x0F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 4;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + need > len) {
            return false;
        }
        for (size_t k = 1; k < need; k++) {
            unsigned char cc = s[i + k];
            if ((cc & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (need == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) {
            return false;
        }
        if (need == 4 && (cp < 0x10000 || cp > 0x10FFFF)) {
            return false;
        }
        i += need;
    }
    return true;
}

static bool
iconv_convert(const char* from,
              const char* to,
              const char* in,
              size_t      in_len,
              char**      out,
              size_t*     out_len,
              char*       err,
              size_t      err_cap)
{
    *out = NULL;
    *out_len = 0;
    if (in_len > (SIZE_MAX - 32) / 4) {
        set_error(err, err_cap, "file is too large to convert");
        return false;
    }
    iconv_t cd = iconv_open(to, from);
    if (cd == (iconv_t)-1) {
        set_error(err, err_cap, "required encoding converter is unavailable");
        return false;
    }
    size_t cap = in_len * 4 + 32;
    char*  buf = (char*)malloc(cap);
    if (!buf) {
        iconv_close(cd);
        set_error(err, err_cap, "out of memory converting file encoding");
        return false;
    }
    char*  in_ptr = (char*)in;
    size_t in_left = in_len;
    char*  out_ptr = buf;
    size_t out_left = cap - 1;
    size_t rc = iconv(cd, &in_ptr, &in_left, &out_ptr, &out_left);
    iconv_close(cd);
    if (rc == (size_t)-1 || in_left != 0) {
        free(buf);
        set_error(err, err_cap, "content cannot be encoded in the target encoding");
        return false;
    }
    size_t produced = (size_t)(out_ptr - buf);
    buf[produced] = '\0';
    *out = buf;
    *out_len = produced;
    return true;
}

static bool
decode_utf8_bytes(const char* data,
                  size_t      len,
                  coding_file_encoding_t enc,
                  char**      out_utf8,
                  size_t*     out_len,
                  char*       err,
                  size_t      err_cap)
{
    if (!utf8_valid((const unsigned char*)data, len)) {
        set_error(err, err_cap, "invalid UTF-8 text");
        return false;
    }
    char* dup = (char*)malloc(len + 1);
    if (!dup) {
        set_error(err, err_cap, "out of memory decoding file");
        return false;
    }
    if (len > 0) {
        memcpy(dup, data, len);
    }
    dup[len] = '\0';
    *out_utf8 = dup;
    *out_len = len;
    if (enc == CODING_FILE_ENCODING_UTF8_BOM) {
        /* BOM already stripped by the caller. */
    }
    return true;
}

bool
coding_file_encoding_decode(const char*             raw,
                            size_t                  raw_len,
                            coding_file_encoding_t* out_enc,
                            char**                  out_utf8,
                            size_t*                 out_len,
                            char*                   err,
                            size_t                  err_cap)
{
    if (out_enc) {
        *out_enc = CODING_FILE_ENCODING_UTF8;
    }
    if (out_utf8) {
        *out_utf8 = NULL;
    }
    if (out_len) {
        *out_len = 0;
    }
    if (!out_enc || !out_utf8 || !out_len) {
        set_error(err, err_cap, "invalid encoding decode arguments");
        return false;
    }
    if (!raw && raw_len > 0) {
        set_error(err, err_cap, "file appears to be binary or unreadable");
        return false;
    }
    if (raw_len == 0) {
        *out_enc = CODING_FILE_ENCODING_UTF8;
        *out_utf8 = strdup("");
        *out_len = 0;
        return *out_utf8 != NULL;
    }

    const unsigned char* bytes = (const unsigned char*)raw;
    if (raw_len >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
        *out_enc = CODING_FILE_ENCODING_UTF8_BOM;
        return decode_utf8_bytes(
            raw + 3, raw_len - 3, CODING_FILE_ENCODING_UTF8_BOM, out_utf8, out_len, err, err_cap);
    }
    bool utf16le = (raw_len >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE);
    bool utf16be = (raw_len >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF);
    if (utf16le || utf16be) {
        if (((raw_len - 2) % 2) != 0) {
            set_error(err, err_cap, "invalid UTF-16 file (odd byte length)");
            return false;
        }
        const char* from = utf16le ? "UTF-16LE" : "UTF-16BE";
        char*       decoded = NULL;
        size_t      decoded_len = 0;
        if (!iconv_convert(from,
                           "UTF-8",
                           raw + 2,
                           raw_len - 2,
                           &decoded,
                           &decoded_len,
                           err,
                           err_cap)) {
            return false;
        }
        if (memchr(decoded, '\0', decoded_len) != NULL) {
            free(decoded);
            set_error(err, err_cap, "file appears to be binary (NUL in decoded UTF-16 text)");
            return false;
        }
        *out_enc = utf16le ? CODING_FILE_ENCODING_UTF16LE : CODING_FILE_ENCODING_UTF16BE;
        *out_utf8 = decoded;
        *out_len = decoded_len;
        return true;
    }

    if (memchr(raw, '\0', raw_len) != NULL) {
        set_error(err, err_cap, "file appears to be binary; use shell_exec or view_image instead");
        return false;
    }
    if (utf8_valid(bytes, raw_len)) {
        *out_enc = CODING_FILE_ENCODING_UTF8;
        return decode_utf8_bytes(
            raw, raw_len, CODING_FILE_ENCODING_UTF8, out_utf8, out_len, err, err_cap);
    }

    /* Fall back to strict GB18030 (which is a superset of GBK). */
    char*  decoded = NULL;
    size_t decoded_len = 0;
    char   conv_err[128] = {0};
    if (!iconv_convert("GB18030",
                       "UTF-8",
                       raw,
                       raw_len,
                       &decoded,
                       &decoded_len,
                       conv_err,
                       sizeof(conv_err)) ||
        memchr(decoded, '\0', decoded_len) != NULL) {
        free(decoded);
        set_error(err,
                  err_cap,
                  "file appears to be binary or uses an unsupported encoding; use shell_exec or view_image instead");
        return false;
    }

    /* Prefer GBK when the bytes round-trip through GBK exactly. */
    coding_file_encoding_t detected = CODING_FILE_ENCODING_GB18030;
    char*                  gbk_bytes = NULL;
    size_t                 gbk_len = 0;
    char                   gbk_err[64] = {0};
    if (coding_file_encoding_encode(CODING_FILE_ENCODING_GBK,
                                    decoded,
                                    decoded_len,
                                    &gbk_bytes,
                                    &gbk_len,
                                    gbk_err,
                                    sizeof(gbk_err)) &&
        gbk_len == raw_len && memcmp(gbk_bytes, raw, raw_len) == 0) {
        detected = CODING_FILE_ENCODING_GBK;
    }
    free(gbk_bytes);

    *out_enc = detected;
    *out_utf8 = decoded;
    *out_len = decoded_len;
    return true;
}

bool
coding_file_encoding_encode(coding_file_encoding_t enc,
                            const char*            utf8,
                            size_t                 utf8_len,
                            char**                 out_bytes,
                            size_t*                out_len,
                            char*                  err,
                            size_t                 err_cap)
{
    if (out_bytes) {
        *out_bytes = NULL;
    }
    if (out_len) {
        *out_len = 0;
    }
    if (!out_bytes || !out_len || (!utf8 && utf8_len > 0)) {
        set_error(err, err_cap, "invalid encoding encode arguments");
        return false;
    }
    if (utf8_len > 0 && !utf8_valid((const unsigned char*)utf8, utf8_len)) {
        set_error(err, err_cap, "content is not valid UTF-8");
        return false;
    }

    if (enc == CODING_FILE_ENCODING_UTF8 || enc == CODING_FILE_ENCODING_UTF8_BOM) {
        size_t bom = (enc == CODING_FILE_ENCODING_UTF8_BOM) ? 3 : 0;
        char*  buf = (char*)malloc(bom + utf8_len + 1);
        if (!buf) {
            set_error(err, err_cap, "out of memory encoding file");
            return false;
        }
        if (bom) {
            buf[0] = (char)0xEF;
            buf[1] = (char)0xBB;
            buf[2] = (char)0xBF;
        }
        if (utf8_len > 0 && utf8) {
            memcpy(buf + bom, utf8, utf8_len);
        }
        buf[bom + utf8_len] = '\0';
        *out_bytes = buf;
        *out_len = bom + utf8_len;
        return true;
    }

    const char* target = NULL;
    int         bom_len = 0;
    unsigned char bom_bytes[2] = {0};
    switch (enc) {
    case CODING_FILE_ENCODING_GBK:
        target = "GBK";
        break;
    case CODING_FILE_ENCODING_GB18030:
        target = "GB18030";
        break;
    case CODING_FILE_ENCODING_UTF16LE:
        target = "UTF-16LE";
        bom_len = 2;
        bom_bytes[0] = 0xFF;
        bom_bytes[1] = 0xFE;
        break;
    case CODING_FILE_ENCODING_UTF16BE:
        target = "UTF-16BE";
        bom_len = 2;
        bom_bytes[0] = 0xFE;
        bom_bytes[1] = 0xFF;
        break;
    default:
        set_error(err, err_cap, "unsupported target file encoding");
        return false;
    }

    char*  converted = NULL;
    size_t converted_len = 0;
    char   conv_err[128] = {0};
    size_t in_len = utf8 ? utf8_len : 0;
    if (!iconv_convert("UTF-8",
                       target,
                       utf8 ? utf8 : "",
                       in_len,
                       &converted,
                       &converted_len,
                       conv_err,
                       sizeof(conv_err))) {
        char msg[192];
        snprintf(msg,
                 sizeof(msg),
                 "content cannot be encoded as %s: contains characters not representable in this encoding",
                 coding_file_encoding_name(enc));
        set_error(err, err_cap, msg);
        return false;
    }
    if (bom_len == 0) {
        *out_bytes = converted;
        *out_len = converted_len;
        return true;
    }
    char* with_bom = (char*)malloc(converted_len + (size_t)bom_len + 1);
    if (!with_bom) {
        free(converted);
        set_error(err, err_cap, "out of memory encoding file");
        return false;
    }
    memcpy(with_bom, bom_bytes, (size_t)bom_len);
    if (converted_len > 0) {
        memcpy(with_bom + bom_len, converted, converted_len);
    }
    with_bom[bom_len + converted_len] = '\0';
    free(converted);
    *out_bytes = with_bom;
    *out_len = converted_len + (size_t)bom_len;
    return true;
}
