#include "services/ai/coding/context/coding_artifact.h"
#include "services/ai/coding/context/coding_artifact_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int
coding_artifact_read(int64_t      user_id,
                     int64_t      session_id,
                     const char*  id,
                     size_t       offset,
                     size_t       max_bytes,
                     char**       out,
                     size_t*      out_len,
                     size_t*      total_len)
{
    if (out) {
        *out = NULL;
    }
    if (out_len) {
        *out_len = 0;
    }
    if (total_len) {
        *total_len = 0;
    }
    if (!out || !coding_artifact_is_valid_id(id)) {
        return -1;
    }
    char path[PATH_MAX];
    if (coding_artifact_path(user_id, session_id, id, path, sizeof(path)) != 0) {
        return -1;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        return -1;
    }
    size_t total = (size_t)st.st_size;
    if (offset > total) {
        offset = total;
    }
    size_t remain = total - offset;
    if (max_bytes == 0) {
        max_bytes = 64u * 1024u;
    }
    if (max_bytes > 1024u * 1024u) {
        max_bytes = 1024u * 1024u;
    }
    size_t want = remain < max_bytes ? remain : max_bytes;
    char*  buf = (char*)malloc(want + 1);
    if (!buf) {
        close(fd);
        return -1;
    }
    size_t got = 0;
    while (got < want) {
        ssize_t n = pread(fd, buf + got, want - got, (off_t)(offset + got));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            close(fd);
            return -1;
        }
        if (n == 0) {
            break;
        }
        got += (size_t)n;
    }
    close(fd);
    buf[got] = '\0';
    *out = buf;
    if (out_len) {
        *out_len = got;
    }
    if (total_len) {
        *total_len = total;
    }
    return 0;
}

char*
coding_artifact_preview(const char* content,
                        size_t      len,
                        size_t      budget,
                        bool        success,
                        const char* id)
{
    const char* src = content ? content : "";
    if (budget < 256) {
        budget = 256;
    }
    if (len <= budget) {
        char* out = (char*)malloc(len + 1);
        if (!out) {
            return NULL;
        }
        memcpy(out, src, len);
        out[len] = '\0';
        return out;
    }
    size_t head = budget * (success ? 40u : 25u) / 100u;
    size_t tail = budget - head;
    if (head > len) {
        head = len;
    }
    if (tail > len - head) {
        tail = len - head;
    }
    char   marker[256];
    int    mlen = snprintf(marker,
                        sizeof(marker),
                        "\n... [artifact %s: %zu bytes, preview %zu/%zu; use read_artifact id=\"%s\" offset=%zu] ...\n",
                        id ? id : "?",
                        len,
                        head,
                        tail,
                        id ? id : "?",
                        head);
    if (mlen < 0) {
        mlen = 0;
    }
    size_t total = head + (size_t)mlen + tail;
    char*  out = (char*)malloc(total + 1);
    if (!out) {
        return NULL;
    }
    size_t pos = 0;
    memcpy(out + pos, src, head);
    pos += head;
    memcpy(out + pos, marker, (size_t)mlen);
    pos += (size_t)mlen;
    if (tail > 0) {
        memcpy(out + pos, src + len - tail, tail);
        pos += tail;
    }
    out[pos] = '\0';
    return out;
}
