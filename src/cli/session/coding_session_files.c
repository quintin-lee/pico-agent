#include "cli/session/coding_session_files_priv.h"
#include "cli/session/coding_session_priv.h"

#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define PICO_AT_FILE_MAX_BYTES   12288
#define PICO_AT_TOTAL_MAX_BYTES  24576

/* -------------------------------------------------------------------------- */
/* @file mentions                                                             */
/* -------------------------------------------------------------------------- */

static bool
is_mention_char(unsigned char c)
{
    return c > 0x20 && c != '@' && c != '"' && c != '\'' && c != '<' && c != '>' && c != '|';
}

/* Parse optional :L10-L30 / :10-30 / :L25 / :25 suffix and truncate cand in-place. */
static bool
parse_line_range_suffix(char* cand, size_t* out_start, size_t* out_end)
{
    if (out_start) {
        *out_start = 0;
    }
    if (out_end) {
        *out_end = 0;
    }
    if (!cand || !cand[0]) {
        return false;
    }
    char* colon = strrchr(cand, ':');
    if (!colon || colon == cand || !colon[1]) {
        return false;
    }
    const char* p = colon + 1;
    if (*p == 'L' || *p == 'l') {
        p++;
    }
    if (!isdigit((unsigned char)*p)) {
        return false;
    }
    char*         endp = NULL;
    unsigned long start = strtoul(p, &endp, 10);
    if (start == 0 || !endp) {
        return false;
    }
    unsigned long end = start;
    if (*endp == '-') {
        p = endp + 1;
        if (*p == 'L' || *p == 'l') {
            p++;
        }
        if (!isdigit((unsigned char)*p)) {
            return false;
        }
        end = strtoul(p, &endp, 10);
        if (end < start || !endp) {
            return false;
        }
    }
    if (*endp != '\0') {
        return false;
    }
    *colon = '\0';
    if (out_start) {
        *out_start = (size_t)start;
    }
    if (out_end) {
        *out_end = (size_t)end;
    }
    return true;
}

static char*
extract_line_range(const char* src,
                   size_t      src_len,
                   size_t      line_start,
                   size_t      line_end,
                   size_t      max_bytes,
                   size_t*     out_len,
                   bool*       out_truncated)
{
    if (out_len) {
        *out_len = 0;
    }
    if (out_truncated) {
        *out_truncated = false;
    }
    pico_cs_buf_t sb = {0};
    size_t        lineno = 1;
    size_t        i = 0;
    while (i < src_len && lineno <= line_end) {
        size_t lstart = i;
        while (i < src_len && src[i] != '\n') {
            i++;
        }
        size_t lend = i;
        if (i < src_len && src[i] == '\n') {
            i++;
        }
        if (lineno >= line_start) {
            char   prefix[32];
            int    plen = snprintf(prefix, sizeof(prefix), "%4zu: ", lineno);
            size_t body_len = lend - lstart;
            if (body_len > 0 && src[lend - 1] == '\r') {
                body_len--;
            }
            if (sb.len + (size_t)plen + body_len + 1 > max_bytes) {
                if (out_truncated) {
                    *out_truncated = true;
                }
                break;
            }
            pico_cs_buf_append_n(&sb, prefix, (size_t)plen);
            if (body_len > 0) {
                pico_cs_buf_append_n(&sb, src + lstart, body_len);
            }
            pico_cs_buf_append_n(&sb, "\n", 1);
        }
        lineno++;
    }
    if (out_len) {
        *out_len = sb.len;
    }
    return sb.data ? sb.data : strdup("");
}

char*
pico_cli_expand_at_mentions(const char* workspace_root,
                            const char* prompt,
                            char*       out_attached_summary,
                            size_t      summary_cap)
{
    if (out_attached_summary && summary_cap > 0) {
        out_attached_summary[0] = '\0';
    }
    if (!prompt) {
        return strdup("");
    }
    if (!workspace_root || !workspace_root[0] || !strchr(prompt, '@')) {
        return strdup(prompt);
    }

    char root_real[PATH_MAX];
    if (!realpath(workspace_root, root_real)) {
        return strdup(prompt);
    }

    pico_cs_buf_t attached = {0};
    pico_cs_buf_t summary = {0};
    char*         seen_keys[16];
    size_t        seen_cnt = 0;
    size_t        total_attached = 0;

    const char* p = prompt;
    while (*p) {
        bool at_boundary = (p == prompt || isspace((unsigned char)p[-1]) ||
                            p[-1] == '(' || p[-1] == '[' || p[-1] == ',');
        if (*p == '@' && at_boundary && is_mention_char((unsigned char)p[1])) {
            const char* start = p + 1;
            const char* end = start;
            while (*end && is_mention_char((unsigned char)*end)) {
                end++;
            }
            size_t tlen = (size_t)(end - start);
            if (tlen > 0 && tlen < 512) {
                char cand[512];
                memcpy(cand, start, tlen);
                cand[tlen] = '\0';

                /* Strip sentence-ending punctuation before checking :L10-L30 suffix */
                size_t trim_len = tlen;
                while (trim_len > 0) {
                    char last = cand[trim_len - 1];
                    if (last == ',' || last == '.' || last == ';' || last == ')' || last == ']') {
                        cand[--trim_len] = '\0';
                    } else {
                        break;
                    }
                }

                char   resolved[PATH_MAX];
                char   err[128];
                bool   found = false;
                bool   has_range = false;
                size_t line_start = 0;
                size_t line_end = 0;

                /* Try parsing optional :L10-L30 / :10-30 / :25 suffix first */
                char   cand_no_range[512];
                snprintf(cand_no_range, sizeof(cand_no_range), "%s", cand);
                size_t rs = 0, re = 0;
                if (parse_line_range_suffix(cand_no_range, &rs, &re)) {
                    if (coding_resolve_path(root_real,
                                            cand_no_range,
                                            false,
                                            false,
                                            false,
                                            resolved,
                                            sizeof(resolved),
                                            err,
                                            sizeof(err)) == 0) {
                        struct stat st;
                        if (stat(resolved, &st) == 0 && S_ISREG(st.st_mode)) {
                            found = true;
                            has_range = true;
                            line_start = rs;
                            line_end = re;
                        }
                    }
                }

                /* Fall back to full token / trailing punctuation stripping */
                if (!found) {
                    size_t clen = tlen;
                    while (clen > 0) {
                        cand[clen] = '\0';
                        if (coding_resolve_path(root_real,
                                                cand,
                                                false,
                                                false,
                                                false,
                                                resolved,
                                                sizeof(resolved),
                                                err,
                                                sizeof(err)) == 0) {
                            struct stat st;
                            if (stat(resolved, &st) == 0 && S_ISREG(st.st_mode)) {
                                found = true;
                                break;
                            }
                        }
                        char last = cand[clen - 1];
                        if (last == ',' || last == '.' || last == ';' || last == ':' ||
                            last == ')' || last == ']') {
                            clen--;
                            continue;
                        }
                        break;
                    }
                }

                if (found && seen_cnt < 16 && total_attached < PICO_AT_TOTAL_MAX_BYTES) {
                    char dedup_key[PATH_MAX + 64];
                    if (has_range) {
                        snprintf(dedup_key,
                                 sizeof(dedup_key),
                                 "%s:%zu-%zu",
                                 resolved,
                                 line_start,
                                 line_end);
                    } else {
                        snprintf(dedup_key, sizeof(dedup_key), "%s", resolved);
                    }
                    bool dup = false;
                    for (size_t k = 0; k < seen_cnt; k++) {
                        if (strcmp(seen_keys[k], dedup_key) == 0) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup) {
                        size_t remaining = PICO_AT_TOTAL_MAX_BYTES - total_attached;
                        size_t limit = remaining < PICO_AT_FILE_MAX_BYTES
                                           ? remaining
                                           : PICO_AT_FILE_MAX_BYTES;
                        size_t flen = 0;
                        bool   trunc = false;
                        char*  bytes = NULL;
                        bool   is_bin = false;
                        if (has_range) {
                            size_t full_len = 0;
                            bool   full_trunc = false;
                            char*  full_bytes = pico_cs_read_file_limited(
                                resolved, 2 * 1024 * 1024, &full_len, &full_trunc);
                            if (full_bytes) {
                                size_t probe = full_len < 4096 ? full_len : 4096;
                                is_bin = (probe > 0 && memchr(full_bytes, '\0', probe) != NULL);
                                if (!is_bin) {
                                    bytes = extract_line_range(full_bytes,
                                                               full_len,
                                                               line_start,
                                                               line_end,
                                                               limit,
                                                               &flen,
                                                               &trunc);
                                }
                                free(full_bytes);
                            }
                        } else {
                            bytes = pico_cs_read_file_limited(resolved, limit, &flen, &trunc);
                            if (bytes) {
                                size_t probe = flen < 4096 ? flen : 4096;
                                is_bin = (probe > 0 && memchr(bytes, '\0', probe) != NULL);
                            }
                        }
                        if (bytes && !is_bin) {
                            seen_keys[seen_cnt++] = strdup(dedup_key);
                            const char* disp = coding_session_files_priv_rel_from_root(root_real, resolved);
                            char        label[PATH_MAX + 64];
                            if (has_range) {
                                if (line_start == line_end) {
                                    snprintf(label, sizeof(label), "%s:L%zu", disp, line_start);
                                } else {
                                    snprintf(label, sizeof(label), "%s:L%zu-L%zu", disp, line_start, line_end);
                                }
                            } else {
                                snprintf(label, sizeof(label), "%s", disp);
                            }
                            if (attached.len == 0) {
                                pico_cs_buf_append(&attached, "\n\n[REFERENCED FILES]\n");
                            }
                            pico_cs_buf_append(&attached, "--- ");
                            pico_cs_buf_append(&attached, label);
                            pico_cs_buf_append(&attached, " ---\n");
                            pico_cs_buf_append_n(&attached, bytes, flen);
                            if (flen == 0 || bytes[flen - 1] != '\n') {
                                pico_cs_buf_append(&attached, "\n");
                            }
                            if (trunc) {
                                pico_cs_buf_append(&attached, "... (truncated)\n");
                            }
                            total_attached += flen;
                            if (summary.len > 0) {
                                pico_cs_buf_append(&summary, ", ");
                            }
                            pico_cs_buf_append(&summary, label);
                        }
                        free(bytes);
                    }
                }
            }
            p = end;
            continue;
        }
        p++;
    }

    for (size_t k = 0; k < seen_cnt; k++) {
        free(seen_keys[k]);
    }
    if (out_attached_summary && summary_cap > 0 && summary.data) {
        snprintf(out_attached_summary, summary_cap, "%s", summary.data);
    }
    free(summary.data);

    if (!attached.data || attached.len == 0) {
        free(attached.data);
        return strdup(prompt);
    }

    pico_cs_buf_t out = {0};
    pico_cs_buf_append(&out, prompt);
    pico_cs_buf_append_n(&out, attached.data, attached.len);
    free(attached.data);
    return out.data ? out.data : strdup(prompt);
}
