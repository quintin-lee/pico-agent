#include "cli/session/coding_session_priv.h"

#include "application/ai/config_provider.h"
#include "common/db.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/model/provider.h"
#include "services/ai/runtime/loop.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PICO_AT_FILE_MAX_BYTES   12288
#define PICO_AT_TOTAL_MAX_BYTES  24576

static const char*
strcasestr_local(const char* hay, const char* needle)
{
    if (!hay || !needle) {
        return NULL;
    }
    if (!needle[0]) {
        return hay;
    }
    size_t nlen = strlen(needle);
    for (const char* p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) {
            return p;
        }
    }
    return NULL;
}

static bool
should_skip_scan_dir(const char* name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
           strcmp(name, ".git") == 0 || strcmp(name, "node_modules") == 0 ||
           strcmp(name, "build") == 0 || strcmp(name, "target") == 0 ||
           strcmp(name, ".cache") == 0 || strcmp(name, "dist") == 0;
}

static const char*
rel_from_root(const char* root_real, const char* full)
{
    size_t rlen = strlen(root_real);
    if (strncmp(full, root_real, rlen) == 0) {
        if (full[rlen] == '/') {
            return full + rlen + 1;
        }
        if (full[rlen] == '\0') {
            return ".";
        }
    }
    return full;
}

/* -------------------------------------------------------------------------- */
/* @file mentions & workspace file discovery                                  */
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
    char*  endp = NULL;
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
    size_t   lineno = 1;
    size_t   i = 0;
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
            char prefix[32];
            int  plen = snprintf(prefix, sizeof(prefix), "%4zu: ", lineno);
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
    char*    seen_keys[16];
    size_t   seen_cnt = 0;
    size_t   total_attached = 0;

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
                            char*  full_bytes = pico_cs_read_file_limited(resolved, 2 * 1024 * 1024, &full_len, &full_trunc);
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
                            const char* disp = rel_from_root(root_real, resolved);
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

typedef struct {
    char* path;
    int   score;
} file_cand_t;

static int
cmp_file_cand(const void* a, const void* b)
{
    const file_cand_t* ca = (const file_cand_t*)a;
    const file_cand_t* cb = (const file_cand_t*)b;
    if (ca->score != cb->score) {
        return ca->score - cb->score;
    }
    size_t la = strlen(ca->path);
    size_t lb = strlen(cb->path);
    if (la != lb) {
        return (la < lb) ? -1 : 1;
    }
    return strcmp(ca->path, cb->path);
}

/* Case-insensitive fuzzy subsequence score; returns -1 if query is not a subsequence. */
static int
fuzzy_subseq_score(const char* rel, const char* query)
{
    size_t qi = 0;
    int    score = 30;
    int    prev_idx = -1;
    for (int ri = 0; rel[ri] && query[qi]; ri++) {
        if (tolower((unsigned char)rel[ri]) == tolower((unsigned char)query[qi])) {
            if (prev_idx >= 0) {
                int gap = ri - prev_idx - 1;
                score += (gap < 8 ? gap : 8);
            } else {
                score += (ri < 12 ? ri : 12);
            }
            if (ri == 0 || rel[ri - 1] == '/' || rel[ri - 1] == '_' || rel[ri - 1] == '-' ||
                rel[ri - 1] == '.') {
                score -= 2;
            }
            prev_idx = ri;
            qi++;
        }
    }
    return query[qi] == '\0' ? (score < 21 ? 21 : score) : -1;
}

static int
score_file_match(const char* rel, const char* base, const char* query)
{
    if (!query || !query[0]) {
        return 0;
    }
    size_t qlen = strlen(query);
    if (strncasecmp(rel, query, qlen) == 0) {
        return 0;
    }
    if (strncasecmp(base, query, qlen) == 0) {
        return 10;
    }
    if (strcasestr_local(rel, query) != NULL) {
        return 20;
    }
    return fuzzy_subseq_score(rel, query);
}

static bool
push_file_cand(file_cand_t** cands, size_t* count, size_t* cap, const char* rel, int score)
{
    if (*count >= *cap) {
        size_t ncap = (*cap == 0) ? 64 : (*cap * 2);
        file_cand_t* nc = (file_cand_t*)realloc(*cands, ncap * sizeof(file_cand_t));
        if (!nc) {
            return false;
        }
        *cands = nc;
        *cap = ncap;
    }
    (*cands)[*count].path = strdup(rel);
    if (!(*cands)[*count].path) {
        return false;
    }
    (*cands)[*count].score = score;
    (*count)++;
    return true;
}

static bool
scan_files_rg(const char*   root_real,
              const char*   query,
              file_cand_t** cands,
              size_t*       count,
              size_t*       cap,
              size_t        hard_limit)
{
    int pfd[2];
    if (pipe(pfd) != 0) {
        return false;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }
    if (pid == 0) {
        close(pfd[0]);
        if (chdir(root_real) != 0) {
            _exit(127);
        }
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char* const argv[] = {
            (char*)"rg",
            (char*)"--files",
            (char*)"--no-ignore-global",
            (char*)"--color=never",
            NULL
        };
        execvp("rg", argv);
        _exit(127);
    }
    close(pfd[1]);
    FILE* fp = fdopen(pfd[0], "r");
    if (!fp) {
        close(pfd[0]);
        int st = 0;
        waitpid(pid, &st, 0);
        return false;
    }
    char*   line = NULL;
    size_t  lcap = 0;
    ssize_t n;
    while (*count < hard_limit && (n = getline(&line, &lcap, fp)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0) {
            continue;
        }
        const char* rel = line;
        if (rel[0] == '.' && rel[1] == '/') {
            rel += 2;
        }
        const char* base = strrchr(rel, '/');
        base = base ? (base + 1) : rel;
        int score = score_file_match(rel, base, query);
        if (score < 0) {
            continue;
        }
        if (!push_file_cand(cands, count, cap, rel, score)) {
            break;
        }
    }
    free(line);
    fclose(fp);
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) {
        return false;
    }
    if (!WIFEXITED(st)) {
        return false;
    }
    int code = WEXITSTATUS(st);
    /* rg returns 0 on matches, 1 on no files found, 127 if rg missing */
    return code == 0 || code == 1;
}

static void
scan_files_walk(const char*   root_real,
                const char*   dir_path,
                int           depth,
                const char*   query,
                file_cand_t** cands,
                size_t*       count,
                size_t*       cap,
                size_t        hard_limit)
{
    if (depth > 6 || *count >= hard_limit) {
        return;
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL && *count < hard_limit) {
        if (should_skip_scan_dir(ent->d_name)) {
            continue;
        }
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name) >= (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (lstat(full, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            scan_files_walk(root_real, full, depth + 1, query, cands, count, cap, hard_limit);
            continue;
        }
        if (!S_ISREG(st.st_mode)) {
            continue;
        }
        const char* rel = rel_from_root(root_real, full);
        int         score = score_file_match(rel, ent->d_name, query);
        if (score < 0) {
            continue;
        }
        if (!push_file_cand(cands, count, cap, rel, score)) {
            break;
        }
    }
    closedir(d);
}

size_t
pico_cli_find_workspace_files(const char* workspace_root,
                              const char* query,
                              char**      out_paths,
                              size_t      max_results)
{
    if (!workspace_root || !workspace_root[0] || !out_paths || max_results == 0) {
        return 0;
    }
    char root_real[PATH_MAX];
    if (!realpath(workspace_root, root_real)) {
        return 0;
    }
    file_cand_t* cands = NULL;
    size_t       cnt = 0;
    size_t       cap = 0;
    if (!scan_files_rg(root_real, query, &cands, &cnt, &cap, 2000)) {
        for (size_t i = 0; i < cnt; i++) {
            free(cands[i].path);
        }
        cnt = 0;
        scan_files_walk(root_real, root_real, 1, query, &cands, &cnt, &cap, 2000);
    }
    if (cnt > 1) {
        qsort(cands, cnt, sizeof(file_cand_t), cmp_file_cand);
    }
    size_t take = cnt < max_results ? cnt : max_results;
    for (size_t i = 0; i < take; i++) {
        out_paths[i] = cands[i].path;
    }
    for (size_t i = take; i < cnt; i++) {
        free(cands[i].path);
    }
    free(cands);
    return take;
}
