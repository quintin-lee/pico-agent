#include "services/ai/coding/compact/coding_compact_priv.h"

#include "csilk/csilk.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define CODING_COMPACT_SIDECAR_SCHEMA_VERSION 1

/* -------------------------------------------------------------------------- */
/* Semantic fingerprint (skips tool output bodies and images)                 */
/* -------------------------------------------------------------------------- */

static void
hash_u64(csilk_sha256_ctx* ctx, uint64_t v)
{
    uint8_t buf[8];
    for (int i = 0; i < 8; i++) {
        buf[i] = (uint8_t)(v & 0xFFu);
        v >>= 8;
    }
    csilk_sha256_update(ctx, buf, sizeof(buf));
}

static void
hash_bytes(csilk_sha256_ctx* ctx, const char* s)
{
    size_t len = s ? strlen(s) : 0;
    hash_u64(ctx, len);
    if (len > 0) {
        csilk_sha256_update(ctx, (const uint8_t*)s, len);
    }
}

char*
coding_compact_semantic_fingerprint_ai(const csilk_ai_message_t* msgs,
                                       size_t                    mc,
                                       size_t                    summarized_end)
{
    if (!msgs && summarized_end > 0) {
        return NULL;
    }
    size_t end = summarized_end;
    if (end > mc) {
        end = mc;
    }
    csilk_sha256_ctx ctx;
    csilk_sha256_init(&ctx);
    hash_u64(&ctx, (uint64_t)end);
    for (size_t i = 0; i < end; i++) {
        const csilk_ai_message_t* m = &msgs[i];
        hash_u64(&ctx, 0x4DULL); /* 'M' separator */
        hash_u64(&ctx, (uint64_t)i);
        hash_bytes(&ctx, m->role);
        bool is_tool = m->role && strcmp(m->role, "tool") == 0;
        if (!is_tool) {
            hash_bytes(&ctx, m->content);
        }
        hash_bytes(&ctx, m->tool_call_id);
        hash_u64(&ctx, (uint64_t)m->tool_call_count);
        for (size_t j = 0; j < m->tool_call_count; j++) {
            hash_bytes(&ctx, m->tool_calls[j].id);
            hash_bytes(&ctx, m->tool_calls[j].name);
            hash_bytes(&ctx, m->tool_calls[j].arguments);
        }
    }
    uint8_t digest[32];
    csilk_sha256_final(&ctx, digest);
    static const char hex[] = "0123456789abcdef";
    char*             out = (char*)malloc(65);
    if (!out) {
        return NULL;
    }
    for (size_t i = 0; i < 32; i++) {
        out[i * 2] = hex[(digest[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    out[64] = '\0';
    return out;
}

/* -------------------------------------------------------------------------- */
/* Sidecar path + atomic persistence                                           */
/* -------------------------------------------------------------------------- */

static const char*
pico_agent_home(void)
{
    const char* env = getenv("PICO_AGENT_HOME");
    if (env && env[0]) {
        return env;
    }
    const char* home = getenv("HOME");
    return (home && home[0]) ? home : "/tmp";
}

char*
coding_compact_precompute_sidecar_dir(void)
{
    const char* base = pico_agent_home();
    size_t      need = strlen(base) + 32;
    char*       dir = (char*)malloc(need);
    if (!dir) {
        return NULL;
    }
    if (strcmp(base, "/tmp") == 0 && !getenv("HOME") && !getenv("PICO_AGENT_HOME")) {
        snprintf(dir, need, "/tmp/pico-agent/precompact");
    } else if (getenv("PICO_AGENT_HOME") && getenv("PICO_AGENT_HOME")[0]) {
        snprintf(dir, need, "%s/precompact", base);
    } else {
        snprintf(dir, need, "%s/.pico-agent/precompact", base);
    }
    return dir;
}

char*
coding_compact_precompute_sidecar_path(const char* session_id)
{
    char* dir = coding_compact_precompute_sidecar_dir();
    if (!dir) {
        return NULL;
    }
    char safe[160];
    size_t si = 0;
    const char* sid = (session_id && session_id[0]) ? session_id : "default";
    for (size_t i = 0; sid[i] && si + 2 < sizeof(safe); i++) {
        unsigned char c = (unsigned char)sid[i];
        if (isalnum(c) || c == '-' || c == '_') {
            safe[si++] = (char)c;
        } else {
            safe[si++] = '_';
        }
    }
    safe[si] = '\0';
    if (si == 0) {
        snprintf(safe, sizeof(safe), "default");
    }
    size_t need = strlen(dir) + strlen(safe) + 32;
    char*  path = (char*)malloc(need);
    if (path) {
        snprintf(path, need, "%s/%s.precompact.json", dir, safe);
    }
    free(dir);
    return path;
}

static int
mkdir_p(const char* path)
{
    if (!path || !path[0]) {
        return -1;
    }
    char  tmp[PATH_MAX];
    size_t n = strlen(path);
    if (n >= sizeof(tmp)) {
        return -1;
    }
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
                return -1;
            }
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    struct stat st;
    return (stat(tmp, &st) == 0 && S_ISDIR(st.st_mode)) ? 0 : -1;
}

static char*
parent_dir_of(const char* path)
{
    const char* slash = path ? strrchr(path, '/') : NULL;
    if (!slash || slash == path) {
        return strdup(".");
    }
    size_t n = (size_t)(slash - path);
    char*  d = (char*)malloc(n + 1);
    if (!d) {
        return NULL;
    }
    memcpy(d, path, n);
    d[n] = '\0';
    return d;
}

void
coding_compact_sidecar_free(coding_compact_sidecar_t* sc)
{
    if (!sc) {
        return;
    }
    free(sc->semantic_fingerprint);
    free(sc->summary);
    memset(sc, 0, sizeof(*sc));
}

bool
coding_compact_precompute_sidecar_save(const char*                     path,
                                       const coding_compact_sidecar_t* sc)
{
    if (!path || !path[0] || !sc || !sc->semantic_fingerprint || !sc->summary) {
        return false;
    }
    char* parent = parent_dir_of(path);
    if (!parent || mkdir_p(parent) != 0) {
        free(parent);
        return false;
    }
    free(parent);

    csilk_json_t* obj = csilk_json_object();
    if (!obj) {
        return false;
    }
    csilk_json_add_int(obj, "schema_version", (int64_t)sc->schema_version);
    csilk_json_add_int(obj, "summarized_end", (int64_t)sc->summarized_end);
    csilk_json_add_int(obj, "drain_to", (int64_t)sc->drain_to);
    csilk_json_add_string(obj, "semantic_fingerprint", sc->semantic_fingerprint);
    csilk_json_add_string(obj, "summary", sc->summary);
    csilk_json_add_number(obj, "created_ms", (double)sc->created_ms);
    csilk_json_add_bool(obj, "giant_turn_split", sc->giant_turn_split);
    size_t len = 0;
    char*  bytes = csilk_json_serialize(obj, &len);
    csilk_json_free(obj);
    if (!bytes) {
        return false;
    }
    char   tmp[PATH_MAX];
    int    n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(tmp)) {
        free(bytes);
        return false;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        free(bytes);
        return false;
    }
    size_t off = 0;
    bool   ok = true;
    while (off < len) {
        ssize_t w = write(fd, bytes + off, len - off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            ok = false;
            break;
        }
        off += (size_t)w;
    }
    if (ok && fsync(fd) != 0) {
        ok = false;
    }
    if (close(fd) != 0) {
        ok = false;
    }
    free(bytes);
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static char*
read_all_text(const char* path, size_t* out_len)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0 || sz > 32 * 1024 * 1024) {
        fclose(fp);
        return NULL;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = (sz > 0) ? fread(buf, 1, (size_t)sz, fp) : 0;
    fclose(fp);
    buf[n] = '\0';
    if (out_len) {
        *out_len = n;
    }
    return buf;
}

bool
coding_compact_precompute_sidecar_load(const char* path, coding_compact_sidecar_t* out)
{
    if (!path || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    size_t len = 0;
    char*  raw = read_all_text(path, &len);
    if (!raw) {
        unlink(path);
        return false;
    }
    csilk_json_t* obj = csilk_json_parse_len(raw, len);
    free(raw);
    if (!obj || !csilk_json_is_object(obj)) {
        csilk_json_free(obj);
        unlink(path);
        return false;
    }
    int64_t schema = csilk_json_get_int(obj, "schema_version");
    const char* fp = csilk_json_get_string(obj, "semantic_fingerprint");
    const char* summary = csilk_json_get_string(obj, "summary");
    if (schema != CODING_COMPACT_SIDECAR_SCHEMA_VERSION || !fp || !fp[0] || !summary) {
        csilk_json_free(obj);
        unlink(path);
        return false;
    }
    out->schema_version = (unsigned)schema;
    out->summarized_end = (size_t)csilk_json_get_int(obj, "summarized_end");
    out->drain_to = (size_t)csilk_json_get_int(obj, "drain_to");
    out->semantic_fingerprint = strdup(fp);
    out->summary = strdup(summary);
    double created = csilk_json_get_number(obj, "created_ms");
    out->created_ms = (created > 0) ? (uint64_t)created : 0;
    out->giant_turn_split = csilk_json_get_bool(obj, "giant_turn_split");
    csilk_json_free(obj);
    if (!out->semantic_fingerprint || !out->summary) {
        coding_compact_sidecar_free(out);
        return false;
    }
    return true;
}
