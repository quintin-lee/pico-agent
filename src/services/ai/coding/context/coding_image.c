#include "services/ai/coding/context/coding_image.h"
#include "application/ai/config_provider.h"
#include "common/ai_config.h"
#include "services/ai/model/vision.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CODING_IMAGE_MAX_BYTES (6U * 1024U * 1024U)

/* Downscale gate: files above this size are candidates for pre-send resize so
 * the vision request stays small (base64 inflates ~1.33x and the request
 * builder previously peaked at ~3x the payload in memory). Vision models
 * downsample internally anyway, so capping the long edge at 2048px loses no
 * recognition accuracy for UI screenshots / photos. */
#define CODING_IMAGE_DOWNSCALE_THRESHOLD_BYTES (2U * 1024U * 1024U)
#define CODING_IMAGE_DOWNSCALE_MAX_EDGE 2048
#define CODING_IMAGE_DOWNSCALE_TIMEOUT_MS 8000

static int64_t
coding_image_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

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


/* -------------------------------------------------------------------------- */
/* Pre-send downscale (optional, best-effort)                                   */
/* -------------------------------------------------------------------------- */

/* Shrink an over-sized image to a temp file via ImageMagick when available.
 * Returns a malloc'd temp path on success (caller unlinks), NULL when no tool
 * is installed, the resize fails/times out, or the result is not smaller. */
static char*
coding_image_downscale_to_temp(const char* abs_path, size_t file_size)
{
    char tmpl[] = "/tmp/pico-img-ds-XXXXXX";
    int  fd = mkstemp(tmpl);
    if (fd < 0) {
        return NULL;
    }
    close(fd);
    (void)unlink(tmpl); /* magick writes its own file at this path */

    /* -auto-orient respects EXIF rotation. The "2048x2048>" geometry must be
     * ONE quoted token: unquoted, the trailing ">" is a shell redirect target
     * and magick sees a bare "2048x2048" (plus an empty output redirect).
     * Output format is inferred from the .png extension; an explicit "PNG:"
     * prefix makes ImageMagick 7 treat it as a filename. Single-quoted paths
     * protect spaces/metacharacters. */
    char out_path[PATH_MAX + 8];
    if (snprintf(out_path, sizeof(out_path), "%s.png", tmpl) >= (int)sizeof(out_path)) {
        (void)unlink(tmpl);
        return NULL;
    }
    char cmd[PATH_MAX * 2 + 384];
    int  n = snprintf(cmd,
                      sizeof(cmd),
                      "magick '%s' -auto-orient -resize '%dx%d>' '%s' 2>/dev/null || "
                      "convert '%s' -auto-orient -resize '%dx%d>' '%s' 2>/dev/null",
                      abs_path,
                      CODING_IMAGE_DOWNSCALE_MAX_EDGE,
                      CODING_IMAGE_DOWNSCALE_MAX_EDGE,
                      out_path,
                      abs_path,
                      CODING_IMAGE_DOWNSCALE_MAX_EDGE,
                      CODING_IMAGE_DOWNSCALE_MAX_EDGE,
                      out_path);
    if (n < 0 || (size_t)n >= sizeof(cmd)) {
        (void)unlink(tmpl);
        return NULL;
    }

    pid_t pid = fork();
    if (pid < 0) {
        return NULL;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                (void)close(devnull);
            }
        }
        execl("/bin/sh", "sh", "-c", cmd, (char*)NULL);
        _exit(127);
    }

    int64_t deadline = coding_image_monotonic_ms() + CODING_IMAGE_DOWNSCALE_TIMEOUT_MS;
    int     status = 0;
    bool    reaped = false;
    while (!reaped) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            reaped = true;
            break;
        }
        if (r < 0) {
            break;
        }
        if (coding_image_monotonic_ms() >= deadline) {
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            (void)unlink(out_path);
            return NULL;
        }
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 20 * 1000 * 1000};
        (void)nanosleep(&ts, NULL);
    }
    if (!reaped || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        (void)unlink(out_path);
        return NULL;
    }
    /* Accept the resized file only when it is actually smaller; otherwise the
     * original was already the better payload. */
    struct stat rst;
    if (stat(out_path, &rst) != 0 || !S_ISREG(rst.st_mode) || rst.st_size == 0 ||
        (size_t)rst.st_size >= file_size) {
        (void)unlink(out_path);
        return NULL;
    }
    /* A resized PHOTO can still exceed the 6MB send ceiling as PNG (a 2048px
     * plasma image is ~21MB). Re-encode to JPEG at a quality ladder until the
     * payload fits; JPEG is the canonical vision-request format and loses no
     * recognition-relevant detail at q>=80. Animated GIFs keep their PNG form
     * (JPEG would drop frames) and simply stay over the ceiling if huge. */
    if ((size_t)rst.st_size > CODING_IMAGE_MAX_BYTES) {
        char jpg_path[PATH_MAX + 8];
        if (snprintf(jpg_path, sizeof(jpg_path), "%s.jpg", tmpl) >= (int)sizeof(jpg_path)) {
            (void)unlink(out_path);
            return NULL;
        }
        static const int k_qualities[] = {85, 75, 65};
        bool got_jpeg = false;
        for (size_t q = 0; q < sizeof(k_qualities) / sizeof(k_qualities[0]); q++) {
            char jcmd[PATH_MAX * 2 + 384];
            int  jn = snprintf(jcmd,
                               sizeof(jcmd),
                               "magick '%s' -quality %d '%s' 2>/dev/null",
                               out_path,
                               k_qualities[q],
                               jpg_path);
            if (jn < 0 || (size_t)jn >= sizeof(jcmd)) {
                continue;
            }
            pid_t jpid = fork();
            if (jpid < 0) {
                continue;
            }
            if (jpid == 0) {
                (void)setpgid(0, 0);
                int devnull = open("/dev/null", O_WRONLY);
                if (devnull >= 0) {
                    (void)dup2(devnull, STDOUT_FILENO);
                    (void)dup2(devnull, STDERR_FILENO);
                    if (devnull > STDERR_FILENO) {
                        (void)close(devnull);
                    }
                }
                execl("/bin/sh", "sh", "-c", jcmd, (char*)NULL);
                _exit(127);
            }
            int jstatus = 0;
            bool jreaped = false;
            int64_t jdeadline = coding_image_monotonic_ms() + CODING_IMAGE_DOWNSCALE_TIMEOUT_MS;
            while (!jreaped) {
                pid_t r = waitpid(jpid, &jstatus, WNOHANG);
                if (r == jpid) {
                    jreaped = true;
                    break;
                }
                if (r < 0) {
                    break;
                }
                if (coding_image_monotonic_ms() >= jdeadline) {
                    (void)kill(-jpid, SIGKILL);
                    (void)kill(jpid, SIGKILL);
                    while (waitpid(jpid, &jstatus, 0) < 0 && errno == EINTR) {
                    }
                    break;
                }
                struct timespec ts = {.tv_sec = 0, .tv_nsec = 20 * 1000 * 1000};
                (void)nanosleep(&ts, NULL);
            }
            if (!jreaped) {
                continue;
            }
            struct stat jst;
            if (WIFEXITED(jstatus) && WEXITSTATUS(jstatus) == 0 && stat(jpg_path, &jst) == 0 &&
                S_ISREG(jst.st_mode) && jst.st_size > 0) {
                got_jpeg = true;
                break;
            }
        }
        if (got_jpeg) {
            (void)unlink(out_path);
            return strdup(jpg_path);
        }
        (void)unlink(jpg_path);
    }
    return strdup(out_path);
}

/* Core encoder; depth 0 reads the original file, depth 1 reads an already
 * downscaled temp (which can never re-trigger downscaling: the temp is a
 * small PNG under the size gate). */
static int
coding_image_encode_data_url_depth(const char* abs_path,
                                   char**      out_data_url,
                                   char*       err_buf,
                                   size_t      err_cap,
                                   int         depth)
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
    /* Size gate is applied AFTER the optional downscale (see below): an
     * over-sized original is only rejected when the downscaled payload still
     * exceeds CODING_IMAGE_MAX_BYTES. */
    if (st.st_size <= 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "image file is empty");
        }
        return -1;
    }
    /* Best-effort pre-send downscale for over-sized images. Any failure
     * (no ImageMagick, timeout, bigger result) falls through to the original
     * bytes, so this is pure payload optimization, never a correctness gate.
     * The recursion depth-1 call re-runs the size gate on the downscaled
     * payload, which is exactly the "reject only if still too big" semantics. */
    if (depth == 0 && (size_t)st.st_size > CODING_IMAGE_DOWNSCALE_THRESHOLD_BYTES) {
        char* ds = coding_image_downscale_to_temp(abs_path, (size_t)st.st_size);
        if (ds) {
            int rc = coding_image_encode_data_url_depth(ds, out_data_url, err_buf, err_cap, 1);
            (void)unlink(ds);
            free(ds);
            return rc;
        }
        /* Downscale unavailable/failed: enforce the ceiling on the original. */
        if ((size_t)st.st_size > CODING_IMAGE_MAX_BYTES) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf,
                         err_cap,
                         "image file exceeds %dMB and cannot be downscaled (install ImageMagick)",
                         CODING_IMAGE_MAX_BYTES / (1024 * 1024));
            }
            return -1;
        }
    } else if ((size_t)st.st_size > CODING_IMAGE_MAX_BYTES) {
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
coding_image_encode_data_url(const char* abs_path,
                             char**      out_data_url,
                             char*       err_buf,
                             size_t      err_cap)
{
    return coding_image_encode_data_url_depth(abs_path, out_data_url, err_buf, err_cap, 0);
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
