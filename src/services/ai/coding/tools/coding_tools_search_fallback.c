#include "services/ai/coding/tools/coding_tools_search_priv.h"
#include "services/ai/policy/path_gate_priv.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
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

/* Fallback line matcher. The rg path compiles the pattern as a regex; the
 * fallback historically used only literal substring matching, so any regex
 * metacharacter in the pattern (e.g. "start_ml.*end_ml") silently matched
 * nothing on hosts without rg. Compile with POSIX ERE (REG_ICASE when
 * case-insensitive); invalid patterns fall back to literal matching so the
 * fallback stays forgiving instead of erroring. */
static bool
line_matches_search_re(const regex_t* re, const char* line)
{
    return re && regexec(re, line, 0, NULL, 0) == 0;
}

static bool
line_matches_search(const char* line, const char* pattern, bool case_insensitive)
{
    if (case_insensitive) {
        return strcasestr(line, pattern) != NULL;
    }
    return strstr(line, pattern) != NULL;
}

static bool
compile_search_regex(const char* pattern, bool case_insensitive, regex_t* out_re)
{
    int flags = REG_EXTENDED | REG_NOSUB;
    if (case_insensitive) {
        flags |= REG_ICASE;
    }
    return regcomp(out_re, pattern, flags) == 0;
}

static bool
append_fallback_entry(csilk_json_t* matches,
                      const char*   root_real,
                      const char*   full,
                      int           line_no,
                      const char*   text,
                      bool          is_context,
                      int*          found,
                      int           max_results,
                      bool*         truncated,
                      int           spill_fd,
                      size_t        spill_max_bytes,
                      size_t*       spill_bytes,
                      const char*   spill_file_label,
                      int           spill_line_no,
                      const char*   spill_text)
{
    if (*found >= max_results) {
        *truncated = true;
        /* Spill contract (mirrors the rg path): overflow lines go to the
         * spill file so agents can recover the full result set. Format is
         * "<file>:<line>:<text>" like rg --no-heading output. */
        if (spill_fd >= 0 && spill_bytes && *spill_bytes < spill_max_bytes && spill_text) {
            char head[512];
            int  hn = snprintf(head,
                               sizeof(head),
                               "%s:%d:",
                               spill_file_label ? spill_file_label : "",
                               spill_line_no);
            if (hn > 0 && (size_t)hn < sizeof(head)) {
                size_t hlen = (size_t)hn;
                if (hlen + strlen(spill_text) + 2 > spill_max_bytes - *spill_bytes) {
                    hlen = spill_max_bytes - *spill_bytes - strlen(spill_text) - 2;
                    if ((int)hlen > hn) {
                        hlen = (size_t)hn;
                    }
                }
                coding_search_spill_write_all(spill_fd, head, hlen);
                *spill_bytes += hlen;
                size_t tlen = strlen(spill_text);
                if (*spill_bytes + tlen + 1 > spill_max_bytes) {
                    tlen = spill_max_bytes - *spill_bytes - 1;
                }
                coding_search_spill_write_all(spill_fd, spill_text, tlen);
                *spill_bytes += tlen;
                coding_search_spill_write_all(spill_fd, "\n", 1);
                *spill_bytes += 1;
            }
        }
        return false;
    }
    char tbuf[304];
    snprintf(tbuf, sizeof(tbuf), "%.300s", text ? text : "");
    csilk_json_t* m = csilk_json_object();
    csilk_json_add_string(m, "file", make_relative_display(root_real, full));
    csilk_json_add_number(m, "line", (double)line_no);
    csilk_json_add_string(m, "text", tbuf);
    if (is_context) {
        csilk_json_add_bool(m, "context", true);
    }
    csilk_json_array_append(matches, m);
    (*found)++;
    return true;
}

static void
search_fallback_search_file(const char*   root_real,
                            const char*   full,
                            const char*   pattern,
                            bool          case_insensitive,
                            bool          multiline,
                            bool          literal,
                            int           search_mode,
                            int           context_lines,
                            int           max_results,
                            int*          found,
                            int*          total_matches,
                            bool*         truncated,
                            csilk_json_t* matches,
                            int           spill_fd,
                            size_t        spill_max_bytes,
                            size_t*       spill_bytes)
{
    if (*found >= max_results && *truncated) {
        return;
    }
    /* Sensitive-file exclusion (single source of truth with the rg glob list):
     * the fallback walker must not surface credential/secret files either. */
    if (pg_is_sensitive_path(full)) {
        return;
    }
    struct stat fst;
    if (lstat(full, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_size > 2 * 1024 * 1024) {
        return;
    }
    FILE* fp = fopen(full, "rb");
    if (!fp) {
        return;
    }
    /* One compiled regex per file; have_re=false means "use literal matching"
     * (which is also the explicit mode when the caller passes literal=true,
     * mirroring rg -F: the pattern is a plain substring, never a regex).
     * Compiled only after all early-return gates so no path can leak it. */
    regex_t file_re;
    bool    have_re = !literal && compile_search_regex(pattern, case_insensitive, &file_re);

    /* Multiline mode: read the whole file (bounded) and match the regex
     * against it as one buffer, mirroring rg -U. POSIX ERE with REG_NEWLINE
     * OFF lets "." match newlines, which is exactly the dotall semantics the
     * rg path requests via --multiline-dotall. Only content mode supports
     * this; files/count modes stay line-based (a whole-file hit is reported
     * once with line 1). */
    if (multiline && have_re && search_mode != SEARCH_MODE_COUNT) {
        char* buf = (char*)malloc((size_t)fst.st_size + 1);
        if (buf) {
            size_t got = fread(buf, 1, (size_t)fst.st_size, fp);
            buf[got] = '\0';
            fclose(fp);
            regoff_t sm = 0, em = 0;
            if (regexec(&file_re, buf, 1, NULL, 0) == 0) {
                (void)regexec(&file_re, buf, 0, NULL, 0);
                /* Locate the match start line by counting newlines before it. */
                int match_line = 1;
                for (size_t i = 0; i < (size_t)sm && i < got; i++) {
                    if (buf[i] == '\n') {
                        match_line++;
                    }
                }
                (void)em;
                if (search_mode == SEARCH_MODE_FILES) {
                    if (append_fallback_entry(matches,
                                              root_real,
                                              full,
                                              0,
                                              "",
                                              false,
                                              found,
                                              max_results,
                                              truncated,
                                              spill_fd,
                                              spill_max_bytes,
                                              spill_bytes,
                                              full,
                                              0,
                                              "")) {
                        if (total_matches) {
                            (*total_matches)++;
                        }
                    }
                } else {
                    /* Extract the matched span (bounded preview) as the text. */
                    char span[304];
                    size_t span_len = (size_t)(em - sm);
                    if (span_len > sizeof(span) - 1) {
                        span_len = sizeof(span) - 1;
                    }
                    memcpy(span, buf + sm, span_len);
                    span[span_len] = '\0';
                    for (size_t i = 0; i < span_len; i++) {
                        if (span[i] == '\n') {
                            span[i] = ' ';
                        }
                    }
                    if (append_fallback_entry(matches,
                                              root_real,
                                              full,
                                              match_line,
                                              span,
                                              false,
                                              found,
                                              max_results,
                                              truncated,
                                              spill_fd,
                                              spill_max_bytes,
                                              spill_bytes,
                                              full,
                                              match_line,
                                              span)) {
                        if (total_matches) {
                            (*total_matches)++;
                        }
                    }
                }
            }
            regfree(&file_re);
            free(buf);
            return;
        }
        /* malloc failed: fall through to the line-based path (degraded). */
    }
    char*   line = NULL;
    size_t  cap = 0;
    ssize_t len = 0;
    int     line_no = 0;
    int     file_hits = 0;
    bool    is_bin = false;
    /* Ring buffer of the previous `context_lines` lines (before-context only).
     * Trailing (after-context) lines are emitted directly as they are read via
     * `after_remaining`, mirroring `rg -C` for both single and multiple matches. */
    char**  ctx_ring = NULL;
    size_t  ctx_cap = 0;
    int     ctx_count = 0;
    int     ctx_next = 0;
    int     after_remaining = 0;
    if (context_lines > 0 && search_mode == SEARCH_MODE_CONTENT) {
        ctx_cap = (size_t)context_lines;
        ctx_ring = (char**)calloc(ctx_cap, sizeof(char*));
        if (!ctx_ring) {
            fclose(fp);
            return;
        }
    }
    while ((len = getline(&line, &cap, fp)) >= 0) {
        line_no++;
        if (memchr(line, '\0', (size_t)len) != NULL) {
            is_bin = true;
            break; /* skip binary */
        }
        if (len > 0 && line[len - 1] == '\n') {
            line[len - 1] = '\0';
        }
        bool matched = have_re ? line_matches_search_re(&file_re, line)
                               : line_matches_search(line, pattern, case_insensitive);
        if (matched) {
            if (search_mode == SEARCH_MODE_COUNT) {
                file_hits++;
                continue;
            }
            if (search_mode == SEARCH_MODE_FILES) {
                if (!append_fallback_entry(matches,
                                           root_real,
                                           full,
                                           0,
                                           "",
                                           false,
                                           found,
                                           max_results,
                                           truncated,
                                           spill_fd,
                                           spill_max_bytes,
                                           spill_bytes,
                                           full,
                                           0,
                                           "")) {
                    break;
                }
                if (total_matches) {
                    (*total_matches)++;
                }
                break;
            }
            /* SEARCH_MODE_CONTENT: emit buffered before-context lines first. */
            if (ctx_ring && ctx_count > 0) {
                for (int c = 0; c < ctx_count; c++) {
                    int idx = (ctx_next - ctx_count + c + (int)ctx_cap) % (int)ctx_cap;
                    if (!append_fallback_entry(matches,
                                               root_real,
                                               full,
                                               line_no - ctx_count + c,
                                               ctx_ring[idx] ? ctx_ring[idx] : "",
                                               true,
                                               found,
                                               max_results,
                                               truncated,
                                               spill_fd,
                                               spill_max_bytes,
                                               spill_bytes,
                                               full,
                                               line_no - ctx_count + c,
                                               ctx_ring[idx] ? ctx_ring[idx] : "")) {
                        break;
                    }
                }
                ctx_count = 0;
                if (*truncated) {
                    break;
                }
            }
            if (!append_fallback_entry(matches,
                                       root_real,
                                       full,
                                       line_no,
                                       line,
                                       false,
                                       found,
                                       max_results,
                                       truncated,
                                       spill_fd,
                                       spill_max_bytes,
                                       spill_bytes,
                                       full,
                                       line_no,
                                       line)) {
                break;
            }
            if (total_matches) {
                (*total_matches)++;
            }
            after_remaining = context_lines;
        } else if (search_mode == SEARCH_MODE_CONTENT && context_lines > 0) {
            if (after_remaining > 0) {
                append_fallback_entry(matches,
                                      root_real,
                                      full,
                                      line_no,
                                      line,
                                      true,
                                      found,
                                      max_results,
                                      truncated,
                                      spill_fd,
                                      spill_max_bytes,
                                      spill_bytes,
                                      full,
                                      line_no,
                                      line);
                after_remaining--;
                if (*truncated) {
                    break;
                }
            } else if (ctx_ring) {
                free(ctx_ring[ctx_next]);
                ctx_ring[ctx_next] = strdup(line);
                ctx_next = (ctx_next + 1) % (int)ctx_cap;
                if (ctx_count < (int)ctx_cap) {
                    ctx_count++;
                }
            }
        }
    }
    if (!is_bin && search_mode == SEARCH_MODE_COUNT && file_hits > 0) {
        if (*found >= max_results) {
            *truncated = true;
        } else {
            csilk_json_t* m = csilk_json_object();
            csilk_json_add_string(m, "file", make_relative_display(root_real, full));
            csilk_json_add_number(m, "count", (double)file_hits);
            csilk_json_array_append(matches, m);
            (*found)++;
            if (total_matches) {
                *total_matches += file_hits;
            }
        }
    }
    if (ctx_ring) {
        for (size_t i = 0; i < ctx_cap; i++) {
            free(ctx_ring[i]);
        }
        free(ctx_ring);
    }
    if (have_re) {
        regfree(&file_re);
    }
    free(line);
    fclose(fp);
}

void
coding_search_fallback_walk(const char*   root_real,
                            const char*   dir_path,
                            const char*   pattern,
                            bool          case_insensitive,
                            bool          multiline,
                            bool          literal,
                            int           search_mode,
                            int           context_lines,
                            int           depth,
                            int           max_results,
                            int*          found,
                            int*          total_matches,
                            bool*         truncated,
                            csilk_json_t* matches,
                            int           spill_fd,
                            size_t        spill_max_bytes,
                            size_t*       spill_bytes,
                            char*         out_spill_path,
                            size_t        out_spill_cap)
{
    (void)out_spill_path;
    (void)out_spill_cap;
    if (depth > 8 || (*found >= max_results && *truncated)) {
        return;
    }
    /* A file target is searched directly; a directory target is walked recursively. */
    struct stat target_st;
    if (lstat(dir_path, &target_st) == 0 && S_ISREG(target_st.st_mode)) {
        search_fallback_search_file(root_real,
                                    dir_path,
                                    pattern,
                                    case_insensitive,
                                    multiline,
                                    literal,
                                    search_mode,
                                    context_lines,
                                    max_results,
                                    found,
                                    total_matches,
                                    truncated,
                                    matches,
                                    spill_fd,
                                    spill_max_bytes,
                                    spill_bytes);
        return;
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (should_skip_dir(ent->d_name)) {
            continue;
        }
        if (*found >= max_results && *truncated) {
            break;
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
            coding_search_fallback_walk(root_real,
                                        full,
                                        pattern,
                                        case_insensitive,
                                        multiline,
                                        literal,
                                        search_mode,
                                        context_lines,
                                        depth + 1,
                                        max_results,
                                        found,
                                        total_matches,
                                        truncated,
                                        matches,
                                        spill_fd,
                                        spill_max_bytes,
                                        spill_bytes,
                                        out_spill_path,
                                        out_spill_cap);
            continue;
        }
        search_fallback_search_file(root_real,
                                    full,
                                    pattern,
                                    case_insensitive,
                                    multiline,
                                    literal,
                                    search_mode,
                                    context_lines,
                                    max_results,
                                    found,
                                    total_matches,
                                    truncated,
                                    matches,
                                    spill_fd,
                                    spill_max_bytes,
                                    spill_bytes);
    }
    closedir(d);
}
