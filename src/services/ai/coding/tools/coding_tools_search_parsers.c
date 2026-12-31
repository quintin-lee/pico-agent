/**
 * @file coding_tools_search_parsers.c
 * @brief rg output line parsers and the spill writer, split out of
 *        coding_tools_search_fallback.c (file-size split): these helpers
 *        decode `rg --no-heading` output for the rg path in
 *        coding_tools_search.c and write truncated-result spill files.
 */
#include "services/ai/coding/tools/coding_tools_search_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

bool
coding_search_parse_rg_line(char*        line,
                            bool         allow_context_sep,
                            char**       out_file,
                            int*         out_line,
                            const char** out_text,
                            bool*        out_is_match)
{
    if (!line || !line[0] || strcmp(line, "--") == 0) {
        return false;
    }
    char* fb_p = NULL;
    char* fb_num_end = NULL;
    int   fb_line = 0;
    char  fb_sep = 0;

    char* p = line;
    while (*p) {
        if ((*p == ':' || (allow_context_sep && *p == '-')) && isdigit((unsigned char)p[1])) {
            char  sep = *p;
            char* num_start = p + 1;
            char* num_end = num_start;
            while (isdigit((unsigned char)*num_end)) {
                num_end++;
            }
            if (*num_end == sep) {
                *p = '\0';
                *num_end = '\0';
                int ln = atoi(num_start);
                if (ln > 0) {
                    /* rg is invoked with resolved absolute paths, so validating the file
                     * prefix prevents filenames containing `-<digits>-` or match text
                     * containing `:<digits>:` from being misparsed. */
                    if (access(line, F_OK) == 0) {
                        *out_file = line;
                        *out_line = ln;
                        *out_text = num_end + 1;
                        if (out_is_match) {
                            *out_is_match = (sep == ':');
                        }
                        return true;
                    }
                    if (!fb_p || (fb_sep == '-' && sep == ':')) {
                        fb_p = p;
                        fb_num_end = num_end;
                        fb_line = ln;
                        fb_sep = sep;
                    }
                }
                *p = sep;
                *num_end = sep;
            }
        }
        p++;
    }
    if (fb_p) {
        *fb_p = '\0';
        *fb_num_end = '\0';
        *out_file = line;
        *out_line = fb_line;
        *out_text = fb_num_end + 1;
        if (out_is_match) {
            *out_is_match = (fb_sep == ':');
        }
        return true;
    }
    return false;
}

void
coding_search_spill_write_all(int fd, const char* data, size_t len)
{
    size_t off = 0;
    while (fd >= 0 && off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        off += (size_t)w;
    }
}

size_t
coding_search_spill_append_entry(int           fd,
                                 const char*   file_label,
                                 int           line_no,
                                 const char*   text,
                                 size_t        spill_max_bytes,
                                 size_t*       spill_bytes)
{
    if (fd < 0 || !spill_bytes || *spill_bytes >= spill_max_bytes || !text) {
        return 0;
    }
    char    head[512];
    size_t  remaining = spill_max_bytes - *spill_bytes;
    size_t  tlen_cap  = strlen(text);
    /* Clamp BEFORE subtracting: when the remaining budget cannot fit the text
     * plus separators, avail is 0 and nothing is written. Computing the clamp
     * by subtracting first (remaining - tlen - 2) wraps size_t to a huge
     * value and turns the head write into an out-of-bounds read. */
    size_t  avail = (tlen_cap + 2 <= remaining) ? remaining - tlen_cap - 2 : 0;
    int     hn    = snprintf(head, sizeof(head), "%s:%d:", file_label ? file_label : "", line_no);
    if (hn <= 0 || (size_t)hn > sizeof(head) || avail == 0) {
        return 0;
    }
    size_t hlen = ((size_t)hn < avail) ? (size_t)hn : avail;
    coding_search_spill_write_all(fd, head, hlen);
    size_t written = hlen;
    size_t tlen    = (tlen_cap < remaining - hlen - 1) ? tlen_cap : remaining - hlen - 1;
    coding_search_spill_write_all(fd, text, tlen);
    written += tlen;
    if (*spill_bytes + written < spill_max_bytes) {
        coding_search_spill_write_all(fd, "\n", 1);
        written += 1;
    }
    *spill_bytes += written;
    return written;
}

bool
coding_search_parse_rg_count_line(char* line, char** out_file, int* out_count)
{
    if (!line || !line[0]) {
        return false;
    }
    char* colon = strrchr(line, ':');
    if (!colon || colon == line || !isdigit((unsigned char)colon[1])) {
        return false;
    }
    char* end = NULL;
    long  v = strtol(colon + 1, &end, 10);
    if (!end || *end != '\0' || v < 0) {
        return false;
    }
    *colon = '\0';
    *out_file = line;
    *out_count = (int)v;
    return true;
}

