#include "services/ai/coding/context/coding_artifact.h"
#include "services/ai/coding/context/coding_artifact_priv.h"
#include "services/ai/coding/context/coding_artifact_watchdog.h"
#include "services/ai/coding/compact/coding_compact.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void
artifact_write_hex(const unsigned char* digest, char* out, size_t hex_len)
{
    static const char k_hex[] = "0123456789abcdef";
    for (size_t i = 0; i < hex_len / 2; i++) {
        out[i * 2] = k_hex[(digest[i] >> 4) & 0xF];
        out[i * 2 + 1] = k_hex[digest[i] & 0xF];
    }
    out[hex_len] = '\0';
}

static bool
artifact_write_all(int fd, const char* data, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

bool
coding_artifact_is_valid_id(const char* id)
{
    if (!id || strlen(id) != CODING_ARTIFACT_ID_HEX) {
        return false;
    }
    for (size_t i = 0; i < CODING_ARTIFACT_ID_HEX; i++) {
        char c = id[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

int
coding_artifact_session_dir(int64_t user_id, int64_t session_id, char* out, size_t out_sz)
{
    if (!out || out_sz == 0) {
        return -1;
    }
    const char* base = getenv("PICO_AGENT_ARTIFACT_DIR");
    if (!base || !base[0]) {
        base = "/tmp/pico-agent-artifacts";
    }
    if (mkdir(base, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    if (user_id < 0) {
        user_id = 0;
    }
    if (session_id < 0) {
        session_id = 0;
    }
    int n = snprintf(out, out_sz, "%s/u%lld-s%lld", base, (long long)user_id, (long long)session_id);
    if (n < 0 || (size_t)n >= out_sz) {
        return -1;
    }
    if (mkdir(out, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

int
coding_artifact_path(int64_t user_id, int64_t session_id, const char* id, char* out, size_t out_sz)
{
    if (!coding_artifact_is_valid_id(id)) {
        return -1;
    }
    char dir[PATH_MAX];
    if (coding_artifact_session_dir(user_id, session_id, dir, sizeof(dir)) != 0) {
        return -1;
    }
    int n = snprintf(out, out_sz, "%s/%s.out", dir, id);
    return (n > 0 && (size_t)n < out_sz) ? 0 : -1;
}

typedef struct {
    char*  name;
    off_t  size;
    time_t mtime;
} artifact_file_t;

static void
artifact_cleanup_dir(const char* dir)
{
    DIR* d = opendir(dir);
    if (!d) {
        return;
    }
    artifact_file_t files[CODING_ARTIFACT_SESSION_MAX_FILES + 64];
    size_t          count = 0;
    size_t          total = 0;
    struct dirent*  ent = NULL;
    while ((ent = readdir(d)) != NULL && count < sizeof(files) / sizeof(files[0])) {
        const char* name = ent->d_name;
        if (!name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        size_t nl = strlen(name);
        if (nl <= 4 || strcmp(name + nl - 4, ".out") != 0) {
            continue;
        }
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir, name) >= (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        files[count].name = strdup(name);
        if (!files[count].name) {
            break;
        }
        files[count].size = st.st_size;
        files[count].mtime = st.st_mtime;
        total += (size_t)st.st_size;
        count++;
    }
    closedir(d);

    size_t limit = CODING_ARTIFACT_SESSION_MAX_FILES;
    size_t max_bytes = CODING_ARTIFACT_SESSION_MAX_BYTES;
    while (count > 0 && (count > limit || total > max_bytes)) {
        size_t oldest = 0;
        for (size_t i = 1; i < count; i++) {
            if (files[i].mtime < files[oldest].mtime) {
                oldest = i;
            }
        }
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir, files[oldest].name) < (int)sizeof(full)) {
            if (unlink(full) == 0) {
                if (total >= (size_t)files[oldest].size) {
                    total -= (size_t)files[oldest].size;
                }
            }
        }
        free(files[oldest].name);
        files[oldest] = files[count - 1];
        count--;
    }
    for (size_t i = 0; i < count; i++) {
        free(files[i].name);
    }
}

void
coding_artifact_cleanup(int64_t user_id, int64_t session_id)
{
    char dir[PATH_MAX];
    if (coding_artifact_session_dir(user_id, session_id, dir, sizeof(dir)) != 0) {
        return;
    }
    artifact_cleanup_dir(dir);
}

bool
coding_artifact_store(int64_t      user_id,
                      int64_t      session_id,
                      const char*  data,
                      size_t       len,
                      char*        id_out,
                      size_t       id_sz,
                      char*        path_out,
                      size_t       path_sz)
{
    if (!data && len > 0) {
        return false;
    }
    if (id_out && id_sz > 0) {
        id_out[0] = '\0';
    }
    if (path_out && path_sz > 0) {
        path_out[0] = '\0';
    }
    if (len > CODING_ARTIFACT_MAX_BYTES) {
        len = CODING_ARTIFACT_MAX_BYTES;
    }
    unsigned char digest[32];
    unsigned int  dlen = 0;
    if (!EVP_Digest(data ? data : "", len, digest, &dlen, EVP_sha256(), NULL) || dlen < 8) {
        return false;
    }
    char id[CODING_ARTIFACT_ID_HEX + 1];
    artifact_write_hex(digest, id, CODING_ARTIFACT_ID_HEX);
    char path[PATH_MAX];
    if (coding_artifact_path(user_id, session_id, id, path, sizeof(path)) != 0) {
        return false;
    }
    if (id_out && id_sz > CODING_ARTIFACT_ID_HEX + 1) {
        snprintf(id_out, id_sz, "%s", id);
    } else if (id_out && id_sz > 0) {
        snprintf(id_out, id_sz, "%.*s", (int)(id_sz - 1), id);
    }
    if (path_out && path_sz > 0) {
        snprintf(path_out, path_sz, "%s", path);
    }
    if (access(path, F_OK) == 0) {
        return true;
    }

    char tmp[PATH_MAX];
    int  tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (tn < 0 || (size_t)tn >= sizeof(tmp)) {
        return false;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno == EEXIST) {
            tmp[0] = '\0';
        } else {
            return false;
        }
    } else {
        bool ok = artifact_write_all(fd, data ? data : "", len);
        if (close(fd) != 0) {
            ok = false;
        }
        if (!ok) {
            unlink(tmp);
            return false;
        }
        if (rename(tmp, path) != 0) {
            if (errno == EEXIST) {
                unlink(tmp);
            } else {
                unlink(tmp);
                return false;
            }
        }
    }
    static unsigned cleanup_counter = 0;
    unsigned        tick = __atomic_fetch_add(&cleanup_counter, 1u, __ATOMIC_RELAXED);
    if ((tick & 31u) == 0) {
        coding_artifact_cleanup(user_id, session_id);
        /* Global watchdog (JeikCode artifact_watchdog port): hourly-throttled
         * lazy pass enforcing the global capacity ceiling. Best effort. */
        (void)coding_artifact_watchdog_maybe_run();
    }
    return true;
}

bool
coding_artifact_store_file(int64_t     user_id,
                           int64_t     session_id,
                           const char* file_path,
                           char*       id_out,
                           size_t      id_sz,
                           char*       path_out,
                           size_t      path_sz)
{
    if (!file_path || !file_path[0]) {
        return false;
    }
    FILE* fp = fopen(file_path, "rb");
    if (!fp) {
        return false;
    }
    size_t cap = CODING_ARTIFACT_MAX_BYTES;
    char*  buf = (char*)malloc(cap);
    if (!buf) {
        fclose(fp);
        return false;
    }
    size_t len = fread(buf, 1, cap, fp);
    fclose(fp);
    bool ok = coding_artifact_store(user_id, session_id, buf, len, id_out, id_sz, path_out, path_sz);
    free(buf);
    return ok;
}

size_t
coding_artifact_adaptive_budget(const char* model_name)
{
    int win = coding_compact_resolve_context_window_for_model(0, model_name);
    if (win <= 256000) {
        return 40u * 1024u;
    }
    if (win >= 1000000) {
        return 50u * 1024u;
    }
    if (win <= 512000) {
        return 43u * 1024u;
    }
    return 47u * 1024u;
}
