#include "services/ai/coding/context/coding_image.h"
#include "application/ai/config_provider.h"
#include "common/ai_config.h"
#include "services/ai/model/vision.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define CODING_IMAGE_MAX_BYTES (6U * 1024U * 1024U)

static const char*
detect_mime_by_magic(const unsigned char* buf, size_t len)
{
    if (len >= 8 && buf[0] == 0x89 && buf[1] == 'P' && buf[2] == 'N' && buf[3] == 'G' &&
        buf[4] == '\r' && buf[5] == '\n' && buf[6] == 0x1A && buf[7] == '\n') {
        return "image/png";
    }
    if (len >= 3 && buf[0] == 0xFF && buf[1] == 0xD8 && buf[2] == 0xFF) {
        return "image/jpeg";
    }
    if (len >= 6 && (memcmp(buf, "GIF87a", 6) == 0 || memcmp(buf, "GIF89a", 6) == 0)) {
        return "image/gif";
    }
    if (len >= 12 && memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 8, "WEBP", 4) == 0) {
        return "image/webp";
    }
    return NULL;
}

static char*
base64_encode_alloc(const unsigned char* src, size_t len, size_t* out_len)
{
    static const char k_b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t enc_len = ((len + 2) / 3) * 4;
    char*  out = (char*)malloc(enc_len + 1);
    if (!out) {
        return NULL;
    }
    size_t di = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = ((uint32_t)src[i]) << 16;
        if (i + 1 < len) {
            v |= ((uint32_t)src[i + 1]) << 8;
        }
        if (i + 2 < len) {
            v |= (uint32_t)src[i + 2];
        }
        out[di++] = k_b64[(v >> 18) & 0x3F];
        out[di++] = k_b64[(v >> 12) & 0x3F];
        out[di++] = (i + 1 < len) ? k_b64[(v >> 6) & 0x3F] : '=';
        out[di++] = (i + 2 < len) ? k_b64[v & 0x3F] : '=';
    }
    out[di] = '\0';
    if (out_len) {
        *out_len = di;
    }
    return out;
}

int
coding_image_encode_data_url(const char* abs_path,
                             char**      out_data_url,
                             char*       err_buf,
                             size_t      err_cap)
{
    if (out_data_url) {
        *out_data_url = NULL;
    }
    if (!abs_path || !abs_path[0] || !out_data_url) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid image path");
        }
        return -1;
    }
    struct stat st;
    if (stat(abs_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "image file does not exist or is not a regular file");
        }
        return -1;
    }
    if (st.st_size <= 0 || (size_t)st.st_size > CODING_IMAGE_MAX_BYTES) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "image file size must be between 1 byte and 6MB");
        }
        return -1;
    }
    FILE* fp = fopen(abs_path, "rb");
    if (!fp) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to open image file");
        }
        return -1;
    }
    size_t         sz = (size_t)st.st_size;
    unsigned char* raw = (unsigned char*)malloc(sz);
    if (!raw) {
        fclose(fp);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "out of memory reading image");
        }
        return -1;
    }
    size_t got = fread(raw, 1, sz, fp);
    fclose(fp);
    if (got != sz) {
        free(raw);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "short read on image file");
        }
        return -1;
    }
    const char* mime = detect_mime_by_magic(raw, got);
    if (!mime) {
        free(raw);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "unsupported image format (expected PNG, JPEG, GIF, or WEBP)");
        }
        return -1;
    }
    size_t b64_len = 0;
    char*  b64 = base64_encode_alloc(raw, got, &b64_len);
    free(raw);
    if (!b64) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "out of memory encoding image");
        }
        return -1;
    }
    size_t ulen = 5 + strlen(mime) + 8 + b64_len + 1;
    char*  url = (char*)malloc(ulen);
    if (!url) {
        free(b64);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "out of memory formatting data URL");
        }
        return -1;
    }
    snprintf(url, ulen, "data:%s;base64,%s", mime, b64);
    free(b64);
    *out_data_url = url;
    return 0;
}

int
coding_image_analyze_files(const char* const* abs_paths,
                           size_t             count,
                           const char*        prompt,
                           const char*        provider_id,
                           const char*        model_name,
                           char**             out_text,
                           char*              err_buf,
                           size_t             err_cap)
{
    if (out_text) {
        *out_text = NULL;
    }
    if (!abs_paths || count == 0 || count > AI_VISION_MAX_IMAGES || !out_text) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "expected 1..%d image files", AI_VISION_MAX_IMAGES);
        }
        return -1;
    }

    char*       urls[AI_VISION_MAX_IMAGES] = {0};
    const char* c_urls[AI_VISION_MAX_IMAGES] = {0};
    for (size_t i = 0; i < count; i++) {
        if (coding_image_encode_data_url(abs_paths[i], &urls[i], err_buf, err_cap) != 0) {
            for (size_t j = 0; j < i; j++) {
                free(urls[j]);
            }
            return -1;
        }
        c_urls[i] = urls[i];
    }

    ai_config_t* cfg = ai_config_acquire();
    if (!cfg || !cfg->providers || cfg->provider_count <= 0) {
        if (cfg) {
            ai_config_release(cfg);
        }
        for (size_t i = 0; i < count; i++) {
            free(urls[i]);
        }
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "no AI provider configured for vision analysis");
        }
        return -1;
    }

    const ai_provider_t* prov = NULL;
    const char*          want_prov = (provider_id && provider_id[0]) ? provider_id : cfg->default_provider;
    if (want_prov && want_prov[0]) {
        for (int i = 0; i < cfg->provider_count; i++) {
            if (strcmp(cfg->providers[i].id, want_prov) == 0) {
                prov = &cfg->providers[i];
                break;
            }
        }
    }
    if (!prov) {
        prov = &cfg->providers[0];
    }

    const char* eff_model = (model_name && model_name[0])
                                ? model_name
                                : (cfg->default_model[0] ? cfg->default_model
                                                         : (prov->model_count > 0 ? prov->models[0] : ""));
    ai_vision_result_t vres;
    memset(&vres, 0, sizeof(vres));
    int rc = ai_vision_analyze_images_ex(
        prov,
        eff_model,
        (prompt && prompt[0]) ? prompt : "Describe this image accurately, noting any UI issues, text, errors, or code visible.",
        c_urls,
        (int)count,
        AI_PRIVACY_FULL,
        true,
        &vres);
    ai_config_release(cfg);

    for (size_t i = 0; i < count; i++) {
        free(urls[i]);
    }
    if (rc != 0 || !vres.text) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "%s", vres.error[0] ? vres.error : "vision analysis failed");
        }
        ai_vision_result_free(&vres);
        return -1;
    }
    *out_text = vres.text;
    vres.text = NULL;
    ai_vision_result_free(&vres);
    return 0;
}
