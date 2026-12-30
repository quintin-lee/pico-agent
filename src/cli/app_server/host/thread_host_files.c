#include "cli/app_server/host/thread_host_files_priv.h"

#include <dirent.h>
#include <limits.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static const char* const k_noise_names[] = {
    "node_modules", "target", "dist", "build", ".deps", "__pycache__",
};

bool
th_files_is_noise_name(const char* name)
{
    for (size_t i = 0; i < sizeof(k_noise_names) / sizeof(k_noise_names[0]); i++) {
        if (strcmp(name, k_noise_names[i]) == 0) return true;
    }
    return false;
}

static int
count_path_segments(const char* rel)
{
    int n = 0;
    for (const char* p = rel; *p; p++) {
        if (*p == '/') n++;
    }
    return rel[0] ? n + 1 : 0;
}

bool
th_files_resolve_rooted(const char* root,
                        const char* rel,
                        char*       out,
                        size_t      cap,
                        char*       err,
                        size_t      err_cap)
{
    if (!root || !root[0] || !out || cap == 0) {
        if (err) snprintf(err, err_cap, "invalid root");
        return false;
    }
    if (!rel) rel = "";
    if (rel[0] == '/') {
        if (err) snprintf(err, err_cap, "absolute paths are not allowed");
        return false;
    }
    /* Reject embedded dot-dot segments before touching the filesystem. */
    {
        const char* p = rel;
        while (*p) {
            if (p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == '\0')) {
                if (err) snprintf(err, err_cap, "path traversal is not allowed");
                return false;
            }
            if (p[0] == '.' && p[1] == '\0') {
                if (err) snprintf(err, err_cap, "path traversal is not allowed");
                return false;
            }
            while (*p && *p != '/') p++;
            while (*p == '/') p++;
        }
    }
    if (count_path_segments(rel) > TH_FILES_MAX_DEPTH) {
        if (err) snprintf(err, err_cap, "path too deep (max %d)", TH_FILES_MAX_DEPTH);
        return false;
    }

    char root_real[PATH_MAX];
    if (!realpath(root, root_real)) {
        if (err) snprintf(err, err_cap, "workspace root does not exist");
        return false;
    }
    if (!rel[0]) {
        if (snprintf(out, cap, "%s", root_real) >= (int)cap) {
            if (err) snprintf(err, err_cap, "path too long");
            return false;
        }
        return true;
    }
    char joined[PATH_MAX];
    if (snprintf(joined, sizeof(joined), "%s/%s", root_real, rel) >= (int)sizeof(joined)) {
        if (err) snprintf(err, err_cap, "path too long");
        return false;
    }
    char real[PATH_MAX];
    if (!realpath(joined, real)) {
        if (err) snprintf(err, err_cap, "path does not exist");
        return false;
    }
    size_t rlen = strlen(root_real);
    if (strncmp(real, root_real, rlen) != 0 ||
        (real[rlen] != '\0' && real[rlen] != '/')) {
        if (err) snprintf(err, err_cap, "path escapes the workspace root");
        return false;
    }
    if (snprintf(out, cap, "%s", real) >= (int)cap) {
        if (err) snprintf(err, err_cap, "path too long");
        return false;
    }
    return true;
}

typedef struct {
    char   name[256];
    bool   is_dir;
    long   size;
    long   mtime;
    size_t order; /* dirs first, then files, each alphabetical by name */
} th_files_entry_t;

static int
cmp_entries(const void* a, const void* b)
{
    const th_files_entry_t* ea = (const th_files_entry_t*)a;
    const th_files_entry_t* eb = (const th_files_entry_t*)b;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    return strcmp(ea->name, eb->name);
}

csilk_json_t*
th_files_list_dir(const char* abs_dir,
                  const char* explicit_name,
                  bool*       out_truncated,
                  char*       err,
                  size_t      err_cap)
{
    if (out_truncated) *out_truncated = false;
    DIR* dp = opendir(abs_dir);
    if (!dp) {
        if (err) snprintf(err, err_cap, "cannot open directory");
        return NULL;
    }
    th_files_entry_t* entries = NULL;
    size_t count = 0, cap = 0;
    struct dirent* de;
    while ((de = readdir(dp)) != NULL) {
        const char* nm = de->d_name;
        if (strcmp(nm, ".") == 0 || strcmp(nm, "..") == 0 || strcmp(nm, ".git") == 0) continue;
        if (!explicit_name && th_files_is_noise_name(nm)) continue;
        if (count >= TH_FILES_MAX_ENTRIES) break;
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", abs_dir, nm) >= (int)sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        if (count == cap) {
            th_files_entry_t* grown = (th_files_entry_t*)realloc(
                entries, (cap + 64) * sizeof(*entries));
            if (!grown) { free(entries); closedir(dp);
                if (err) snprintf(err, err_cap, "out of memory");
                return NULL; }
            entries = grown;
            cap += 64;
        }
        th_files_entry_t* e = &entries[count++];
        snprintf(e->name, sizeof(e->name), "%s", nm);
        e->is_dir = S_ISDIR(st.st_mode) ? true : false;
        e->size = e->is_dir ? 0 : (long)st.st_size;
        e->mtime = (long)st.st_mtime;
        e->order = count;
    }
    closedir(dp);

    bool truncated = false;
    if (entries) {
        qsort(entries, count, sizeof(*entries), cmp_entries);
        if (count >= TH_FILES_MAX_ENTRIES) {
            /* Probe whether the level actually has more entries. */
            DIR* probe = opendir(abs_dir);
            if (probe) {
                size_t total = 0;
                while ((de = readdir(probe)) != NULL) {
                    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0 ||
                        strcmp(de->d_name, ".git") == 0) continue;
                    if (!explicit_name && th_files_is_noise_name(de->d_name)) continue;
                    total++;
                    if (total > TH_FILES_MAX_ENTRIES) break;
                }
                closedir(probe);
                truncated = total > TH_FILES_MAX_ENTRIES;
            }
        }
    }
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < count; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", entries[i].name);
        csilk_json_add_string(o, "kind", entries[i].is_dir ? "dir" : "file");
        csilk_json_add_int(o, "size", entries[i].size);
        csilk_json_add_int(o, "mtimeMs", entries[i].mtime * 1000);
        csilk_json_array_append(arr, o);
    }
    free(entries);
    if (out_truncated) *out_truncated = truncated;
    return arr;
}

bool
th_files_sniff_binary(const unsigned char* buf, size_t len)
{
    size_t n = len < 8192 ? len : 8192;
    for (size_t i = 0; i < n; i++) {
        if (buf[i] == 0x00) return true;
    }
    return false;
}

const char*
th_files_image_mime(const char* ext)
{
    if (!ext) return NULL;
    if (strcasecmp(ext, "png") == 0) return "image/png";
    if (strcasecmp(ext, "jpg") == 0 || strcasecmp(ext, "jpeg") == 0) return "image/jpeg";
    if (strcasecmp(ext, "gif") == 0) return "image/gif";
    if (strcasecmp(ext, "webp") == 0) return "image/webp";
    return NULL;
}

static char*
b64_encode(const unsigned char* data, size_t len)
{
    if (len > (size_t)INT_MAX) return NULL;
    /* EVP_EncodeBlock writes 4 bytes per 3 input bytes + NUL. */
    char* out = (char*)malloc(((len + 2) / 3) * 4 + 1);
    if (!out) return NULL;
    int n = EVP_EncodeBlock((unsigned char*)out, data, (int)len);
    if (n < 0) { free(out); return NULL; }
    return out;
}

bool
th_files_read(const char* path,
              size_t      max_bytes,
              th_files_read_t* out,
              char*       err,
              size_t      err_cap)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    snprintf(out->encoding, sizeof(out->encoding), "%s", "binary-unsupported");

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (err) snprintf(err, err_cap, "file does not exist or is not a regular file");
        return false;
    }
    out->size = (long)st.st_size;

    /* Decide image vs text by extension before reading content. */
    const char* dot = strrchr(path, '.');
    const char* ext = (dot && dot[1]) ? dot + 1 : NULL;
    const char* mime = th_files_image_mime(ext);
    bool is_svg = ext && strcasecmp(ext, "svg") == 0;

    FILE* fp = fopen(path, "rb");
    if (!fp) {
        if (err) snprintf(err, err_cap, "cannot open file");
        return false;
    }
    if (mime && (size_t)st.st_size > TH_FILES_MAX_IMAGE_BYTES) {
        fclose(fp);
        return true; /* binary-unsupported */
    }

    size_t read_cap = mime
        ? (max_bytes && max_bytes < TH_FILES_MAX_IMAGE_BYTES ? max_bytes : TH_FILES_MAX_IMAGE_BYTES)
        : (max_bytes ? max_bytes : TH_FILES_MAX_READ_BYTES);
    if (!mime && read_cap > TH_FILES_MAX_READ_BYTES) {
        read_cap = TH_FILES_MAX_READ_BYTES;
    }
    /* Check image size before reading: never return a partially truncated image. */
    if (mime && (size_t)st.st_size > read_cap) {
        fclose(fp);
        return true; /* binary-unsupported */
    }

    /* For text, read up to read_cap + 1 bytes so exact-fit files (got == read_cap)
     * are not falsely flagged as truncated. */
    size_t buf_cap = mime ? (size_t)st.st_size : (read_cap + 1);
    if (buf_cap == 0) buf_cap = 1;
    unsigned char* buf = (unsigned char*)malloc(buf_cap);
    if (!buf) { fclose(fp); if (err) snprintf(err, err_cap, "out of memory"); return false; }
    size_t got = mime ? fread(buf, 1, (size_t)st.st_size, fp)
                      : fread(buf, 1, buf_cap, fp);
    bool read_error = ferror(fp) != 0;
    fclose(fp);
    if (read_error) { free(buf); if (err) snprintf(err, err_cap, "read error"); return false; }

    /* Handle images BEFORE binary sniffing: real PNG/JPEG/GIF/WEBP payloads
     * routinely contain 0x00 bytes (e.g. PNG IHDR chunk length). */
    if (mime) {
        char* b64 = b64_encode(buf, got);
        if (!b64) { free(buf); if (err) snprintf(err, err_cap, "out of memory"); return false; }
        free(buf);
        out->content = b64;
        snprintf(out->mime, sizeof(out->mime), "%s", mime);
        snprintf(out->encoding, sizeof(out->encoding), "%s", "base64");
        return true;
    }

    if (!is_svg && th_files_sniff_binary(buf, got)) {
        free(buf);
        return true; /* binary-unsupported */
    }

    /* utf8 text: only trim a trailing incomplete UTF-8 sequence when truncated. */
    bool truncated = got > read_cap;
    size_t keep = truncated ? read_cap : got;
    if (truncated) {
        size_t cont = 0;
        size_t idx = keep;
        while (idx > 0 && (buf[idx - 1] & 0xc0) == 0x80) {
            idx--;
            cont++;
        }
        if (idx > 0 && (buf[idx - 1] & 0x80)) {
            unsigned char lead = buf[idx - 1];
            size_t need = (lead & 0xe0) == 0xc0 ? 2 :
                          (lead & 0xf0) == 0xe0 ? 3 :
                          (lead & 0xf8) == 0xf0 ? 4 : 1;
            if (need > 1 && 1 + cont < need) {
                keep = idx - 1;
            }
        }
    }
    char* text = (char*)malloc(keep + 1);
    if (!text) { free(buf); if (err) snprintf(err, err_cap, "out of memory"); return false; }
    memcpy(text, buf, keep);
    text[keep] = '\0';
    free(buf);
    out->content = text;
    out->truncated = truncated;
    snprintf(out->encoding, sizeof(out->encoding), "%s", "utf8");
    return true;
}

void
th_files_read_free(th_files_read_t* r)
{
    if (!r) return;
    free(r->content);
    r->content = NULL;
}