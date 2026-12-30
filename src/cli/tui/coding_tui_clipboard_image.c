/**
 * @file coding_tui_clipboard_image.c
 * @brief Clipboard image paste for the TUI (Phase 1: system-clipboard channel).
 *
 * Terminals cannot deliver image binaries over stdin — even image-capable
 * terminals (kitty/iTerm2/WezTerm) emit only text on Ctrl+V — so pasting an
 * image means reading the SYSTEM clipboard out-of-band:
 *
 *   Wayland:  wl-paste --type image/png   (fallback: wl-copy --type ...)
 *   X11:      xclip -selection clipboard -t image/png -o
 *   macOS:    pngpaste (Homebrew)
 *
 * The fetched bytes are magic-number validated against exactly the formats
 * coding_image_encode_data_url accepts (PNG/JPEG/GIF/WEBP, <= 6MB), written
 * to a per-session temp dir (0700, mkstemp), and registered into
 * app->pending_images — reusing the existing /image attachment pipeline
 * (worker copies paths, coding_image_analyze_files encodes them) unchanged.
 *
 * Threading: the fetch runs on a dedicated worker thread (same discipline as
 * coding_tui_clipboard.c) so the render loop never blocks on a clipboard
 * helper that may hang; state updates happen under app->state_lock and the
 * render loop is woken via tui_wake().
 */
#include "cli/tui/coding_tui_clip_image_priv.h"
#include "cli/tui/coding_tui_priv.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* Same ceiling as coding_image_encode_data_url (PNG/JPEG/GIF/WEBP, max 6MB). */
#define TUI_CLIP_IMAGE_MAX_BYTES (6 * 1024 * 1024)
#define TUI_CLIP_IMAGE_TIMEOUT_MS 3000

/* -------------------------------------------------------------------------- */
/* Format sniffing                                                              */
/* -------------------------------------------------------------------------- */

static const char*
sniff_image_ext(const unsigned char* d, size_t n)
{
    if (n >= 8 && memcmp(d, "\x89PNG\r\n\x1a\n", 8) == 0) {
        return "png";
    }
    if (n >= 3 && d[0] == 0xff && d[1] == 0xd8 && d[2] == 0xff) {
        return "jpg";
    }
    if (n >= 6 && (memcmp(d, "GIF87a", 6) == 0 || memcmp(d, "GIF89a", 6) == 0)) {
        return "gif";
    }
    if (n >= 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0) {
        return "webp";
    }
    return NULL;
}

/* -------------------------------------------------------------------------- */
/* Temp file lifecycle                                                          */
/* -------------------------------------------------------------------------- */

static bool
ensure_clip_image_dir(char* out_dir, size_t cap)
{
    const char* home = getenv("PICO_AGENT_HOME");
    char        base[PATH_MAX];
    if (home && home[0] &&
        snprintf(base, sizeof(base), "%s/tui-clip-images", home) < (int)sizeof(base)) {
        /* per-user base; mkdtemp below adds the session-specific part */
    } else {
        const char* h = getenv("HOME");
        if (!h || !h[0] ||
            snprintf(base, sizeof(base), "%s/.pico-agent/tui-clip-images", h) >= (int)sizeof(base)) {
            return false;
        }
    }
    if (mkdir(base, 0700) != 0 && errno != EEXIST) {
        return false;
    }
    char tmpl[PATH_MAX];
    if (snprintf(tmpl, sizeof(tmpl), "%s/sess-XXXXXX", base) >= (int)sizeof(tmpl)) {
        return false;
    }
    if (!mkdtemp(tmpl)) {
        return false;
    }
    return snprintf(out_dir, cap, "%s", tmpl) < (int)cap;
}

static void
remove_dir_recursive(const char* dir)
{
    if (!dir || !dir[0]) {
        return;
    }
    /* Only flat image files live here; unlink then rmdir. */
    DIR* d = opendir(dir);
    if (d) {
        struct dirent* ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
                continue;
            }
            char p[PATH_MAX];
            if (snprintf(p, sizeof(p), "%s/%s", dir, ent->d_name) < (int)sizeof(p)) {
                (void)unlink(p);
            }
        }
        closedir(d);
    }
    (void)rmdir(dir);
}

/* -------------------------------------------------------------------------- */
/* Attachment registration                                                      */
/* -------------------------------------------------------------------------- */

void* tui_clip_image_worker(void* arg);

/* Caller holds state_lock. Registers one pasted image path into
 * pending_images (marked pasted) and returns 0 on success. */
static int
register_pasted_image_locked(tui_app_t* app, const char* path)
{
    if (app->pending_image_count >= AI_VISION_MAX_IMAGES) {
        return -1;
    }
    snprintf(app->pending_images[app->pending_image_count], PATH_MAX, "%s", path);
    app->pending_image_pasted[app->pending_image_count] = true;
    app->pending_image_count++;
    if (!app->clip_image_dir[0]) {
        snprintf(app->clip_image_dir, sizeof(app->clip_image_dir), "%s", path);
        /* Store the dir, not the file: strip the last path component. */
        char* slash = strrchr(app->clip_image_dir, '/');
        if (slash) {
            *slash = '\0';
        } else {
            app->clip_image_dir[0] = '\0';
        }
    }
    return 0;
}

void
tui_paste_clip_image(tui_app_t* app)
{
    if (!app) {
        return;
    }
    const char* cmd = tui_clip_image_select_cmd();
    if (!cmd) {
        tui_add_error_msg(app, "Clipboard image paste is not supported on this platform.");
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    if (app->clip_image_busy || app->clip_image_thread_valid) {
        pthread_mutex_unlock(&app->state_lock);
        return; /* one fetch at a time */
    }
    app->clip_image_busy = true;
    app->clip_image_thread_valid = true; /* claim before spawning */
    app->clip_image_req_seq++;
    pthread_mutex_unlock(&app->state_lock);

    pthread_t th;
    if (pthread_create(&th, NULL, tui_clip_image_worker, app) != 0) {
        pthread_mutex_lock(&app->state_lock);
        app->clip_image_busy = false;
        app->clip_image_thread_valid = false;
        pthread_mutex_unlock(&app->state_lock);
        tui_add_error_msg(app, "failed to start clipboard image worker");
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    app->clip_image_thread = th;
    pthread_mutex_unlock(&app->state_lock);
}

void*
tui_clip_image_worker(void* arg)
{
    tui_app_t* app = (tui_app_t*)arg;
    char*      data = NULL;
    size_t     data_len = 0;
    char*      err = NULL;
    const char* cmd = tui_clip_image_select_cmd();
    if (cmd) {
        data = tui_clip_image_capture(
            cmd, TUI_CLIP_IMAGE_MAX_BYTES, TUI_CLIP_IMAGE_TIMEOUT_MS, &data_len, &err);
    }

    char result_path[PATH_MAX + 8] = {0};
    if (data) {
        const char* ext = sniff_image_ext((const unsigned char*)data, data_len);
        if (!ext) {
            free(err);
            err = strdup("clipboard content is not a supported image (PNG/JPEG/GIF/WEBP)");
        } else {
            char dir[PATH_MAX] = {0};
            if (!ensure_clip_image_dir(dir, sizeof(dir))) {
                err = strdup("cannot create clipboard image temp dir");
            } else {
                char file_tmpl[PATH_MAX];
                /* mkstemp requires the XXXXX X suffix as the LAST characters of
                 * the template — "paste-XXXXXX.png" always fails with EINVAL. */
                if (snprintf(file_tmpl, sizeof(file_tmpl), "%s/paste-XXXXXX", dir) >=
                    (int)sizeof(file_tmpl)) {
                    err = strdup("temp path too long");
                } else {
                    int fd = mkstemp(file_tmpl);
                    if (fd < 0) {
                        err = strdup("cannot create clipboard image temp file");
                    } else {
                        ssize_t w = write(fd, data, data_len);
                        close(fd);
                        if (w != (ssize_t)data_len) {
                            (void)unlink(file_tmpl);
                            err = strdup("failed to write clipboard image temp file");
                        } else {
                            /* Add the sniffed extension for readability; the
                             * encoder detects MIME by magic bytes, not name. */
                            char named[PATH_MAX + 8];
                            snprintf(named, sizeof(named), "%s.%s", file_tmpl, ext);
                            if (rename(file_tmpl, named) == 0) {
                                snprintf(result_path, sizeof(result_path), "%s", named);
                            } else {
                                snprintf(result_path, sizeof(result_path), "%s", file_tmpl);
                            }
                        }
                    }
                }
            }
        }
        free(data);
        data = NULL;
    }

    pthread_mutex_lock(&app->state_lock);
    app->clip_image_busy = false;
    if (result_path[0]) {
        int rc = register_pasted_image_locked(app, result_path);
        char  msg[PATH_MAX + 80];
        if (rc == 0) {
            snprintf(msg,
                     sizeof(msg),
                     "Pasted image [%zu/%d] (temporary; sent with next prompt).",
                     app->pending_image_count,
                     AI_VISION_MAX_IMAGES);
        } else {
            snprintf(msg,
                     sizeof(msg),
                     "Max %d images per turn (use /image clear).",
                     AI_VISION_MAX_IMAGES);
            (void)unlink(result_path);
        }
        snprintf(app->toast_msg, sizeof(app->toast_msg), " %.110s", msg);
        app->toast_until_ms = tui_monotonic_ms() + 4000;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        tui_wake(app);
    } else {
        /* Hand ownership of the diagnostic to the transcript entry; err must
         * not be freed again below (double free). */
        char* msg = err;
        if (!msg) {
            msg = strdup("clipboard image paste failed");
        }
        pthread_mutex_unlock(&app->state_lock);
        tui_add_error_msg(app, msg);
        free(msg);
        err = NULL;
    }
    free(err);

    pthread_mutex_lock(&app->state_lock);
    app->clip_image_thread_valid = false;
    pthread_mutex_unlock(&app->state_lock);
    return NULL;
}

void
tui_clip_image_shutdown(tui_app_t* app)
{
    if (!app) {
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    bool      need_join = app->clip_image_thread_valid;
    pthread_t th = app->clip_image_thread;
    pthread_mutex_unlock(&app->state_lock);
    if (need_join) {
        pthread_join(th, NULL);
    }
    /* Remove session temp images (never user files attached via /image). */
    pthread_mutex_lock(&app->state_lock);
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", app->clip_image_dir);
    for (size_t i = 0; i < app->pending_image_count; i++) {
        if (app->pending_image_pasted[i]) {
            (void)unlink(app->pending_images[i]);
        }
    }
    pthread_mutex_unlock(&app->state_lock);
    remove_dir_recursive(dir);
}

/* Remove pasted (session-temp) images; user /image files are untouched.
 * Caller holds state_lock. */
void
tui_clip_image_clear_pasted_locked(tui_app_t* app)
{
    if (!app) {
        return;
    }
    for (size_t i = 0; i < app->pending_image_count; i++) {
        if (app->pending_image_pasted[i]) {
            (void)unlink(app->pending_images[i]);
            app->pending_image_pasted[i] = false;
        }
    }
}