#include "services/ai/coding/tools/coding_tools_diff_internal_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
normalize_line_fuzzy(const char* src, char* out, size_t cap, int level)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!src) {
        return;
    }
    size_t len = strlen(src);
    size_t start = 0;
    size_t end = len;
    if (level >= 2) {
        while (start < end && (src[start] == ' ' || src[start] == '\t')) {
            start++;
        }
    }
    if (level >= 1) {
        while (end > start && (src[end - 1] == ' ' || src[end - 1] == '\t' || src[end - 1] == '\r')) {
            end--;
        }
    }
    size_t pos = 0;
    size_t i = start;
    while (i < end && pos + 1 < cap) {
        unsigned char c = (unsigned char)src[i];
        if (level >= 3 && c == 0xe2 && i + 2 < end) {
            unsigned char c1 = (unsigned char)src[i + 1];
            unsigned char c2 = (unsigned char)src[i + 2];
            if (c1 == 0x80 && (c2 == 0x98 || c2 == 0x99)) {
                out[pos++] = '\'';
                i += 3;
                continue;
            }
            if (c1 == 0x80 && (c2 == 0x9c || c2 == 0x9d)) {
                out[pos++] = '"';
                i += 3;
                continue;
            }
            if (c1 == 0x80 && (c2 == 0x93 || c2 == 0x94)) {
                out[pos++] = '-';
                i += 3;
                continue;
            }
        } else if (level >= 3 && c == 0xc2 && i + 1 < end && (unsigned char)src[i + 1] == 0xa0) {
            out[pos++] = ' ';
            i += 2;
            continue;
        }
        out[pos++] = (char)c;
        i++;
    }
    out[pos] = '\0';
}

static bool
lines_equal_level(const char* a, const char* b, int level)
{
    if (level == 0) {
        return strcmp(a, b) == 0;
    }
    char na[2048];
    char nb[2048];
    normalize_line_fuzzy(a, na, sizeof(na), level);
    normalize_line_fuzzy(b, nb, sizeof(nb), level);
    return strcmp(na, nb) == 0;
}

static bool
match_lines_at(const coding_diff_line_vec_t* orig, size_t at, const coding_diff_line_vec_t* expected, int level)
{
    if (at + expected->count > orig->count) {
        return false;
    }
    for (size_t i = 0; i < expected->count; i++) {
        if (!lines_equal_level(orig->lines[at + i], expected->lines[i], level)) {
            return false;
        }
    }
    return true;
}

static bool
find_anchor_line(const coding_diff_line_vec_t* orig, size_t min_idx, const char* anchor, size_t* out_idx)
{
    if (!orig || !anchor || !anchor[0] || min_idx >= orig->count) {
        return false;
    }
    for (size_t i = min_idx; i < orig->count; i++) {
        if (strstr(orig->lines[i], anchor) != NULL) {
            *out_idx = i;
            return true;
        }
    }
    char norm_a[512];
    normalize_line_fuzzy(anchor, norm_a, sizeof(norm_a), 2);
    if (norm_a[0]) {
        for (size_t i = min_idx; i < orig->count; i++) {
            char norm_l[2048];
            normalize_line_fuzzy(orig->lines[i], norm_l, sizeof(norm_l), 2);
            if (strstr(norm_l, norm_a) != NULL) {
                *out_idx = i;
                return true;
            }
        }
    }
    return false;
}

static bool
find_hunk_position(const coding_diff_line_vec_t* orig,
                   size_t            min_idx,
                   size_t            hint_idx,
                   bool              has_hint,
                   const coding_diff_line_vec_t* expected,
                   size_t*           out_pos)
{
    if (expected->count == 0) {
        size_t pos = has_hint ? hint_idx : min_idx;
        if (pos < min_idx) {
            pos = min_idx;
        }
        if (pos > orig->count) {
            pos = orig->count;
        }
        *out_pos = pos;
        return true;
    }
    if (min_idx + expected->count > orig->count) {
        return false;
    }
    size_t max_pos = orig->count - expected->count;
    for (int level = 0; level <= 3; level++) {
        if (has_hint) {
            size_t center = hint_idx;
            if (center < min_idx) {
                center = min_idx;
            }
            if (center > max_pos) {
                center = max_pos;
            }
            if (match_lines_at(orig, center, expected, level)) {
                *out_pos = center;
                return true;
            }
            for (size_t delta = 1; delta <= 50; delta++) {
                if (center >= min_idx + delta && match_lines_at(orig, center - delta, expected, level)) {
                    *out_pos = center - delta;
                    return true;
                }
                if (center + delta <= max_pos && match_lines_at(orig, center + delta, expected, level)) {
                    *out_pos = center + delta;
                    return true;
                }
            }
        }
        for (size_t pos = min_idx; pos <= max_pos; pos++) {
            if (match_lines_at(orig, pos, expected, level)) {
                *out_pos = pos;
                return true;
            }
        }
    }
    return false;
}

int
coding_diff_apply_unified_internal(const char* old_text,
                         const char* patch,
                         char**      out_new_text,
                         size_t*     out_new_len,
                         char*       err_buf,
                         size_t      err_cap)
{
    bool       had_crlf = (old_text && strstr(old_text, "\r\n") != NULL);
    bool       trailing_nl = false;
    coding_diff_line_vec_t orig = coding_diff_split_lines(old_text, &trailing_nl);
    coding_diff_line_vec_t out = {0};
    coding_diff_line_vec_t pl = coding_diff_split_lines(patch, NULL);
    coding_tools_diff_priv_strip_trailing_cr(&orig);
    coding_tools_diff_priv_strip_trailing_cr(&pl);

    size_t orig_idx = 0;
    size_t pi = 0;
    int    hunk_count = 0;

    while (pi < pl.count) {
        const char* line = pl.lines[pi];
        if (strncmp(line, "@@", 2) != 0) {
            pi++;
            continue;
        }
        int    old_start = 0;
        int    old_count = 1;
        int    new_start = 0;
        int    new_count = 1;
        bool   has_hint = false;
        size_t anchor_idx = 0;
        bool   has_anchor = false;
        if (sscanf(line, "@@ -%d,%d +%d,%d @@", &old_start, &old_count, &new_start, &new_count) >= 1) {
            has_hint = (old_start > 0);
        } else if (sscanf(line, "@@ -%d +%d @@", &old_start, &new_start) >= 1) {
            has_hint = (old_start > 0);
        } else if (strcmp(line, "@@") == 0) {
            has_hint = false;
        } else if (strncmp(line, "@@ ", 3) == 0) {
            /* Codex V4A context anchor header: "@@ <symbol or line>" */
            const char* a = line + 3;
            while (*a == ' ' || *a == '\t') {
                a++;
            }
            size_t alen = strlen(a);
            if (alen >= 3 && strcmp(a + alen - 3, " @@") == 0) {
                alen -= 3;
            }
            while (alen > 0 && (a[alen - 1] == ' ' || a[alen - 1] == '\t')) {
                alen--;
            }
            if (alen > 0) {
                char anchor[512];
                size_t copy = alen < sizeof(anchor) - 1 ? alen : sizeof(anchor) - 1;
                memcpy(anchor, a, copy);
                anchor[copy] = '\0';
                if (find_anchor_line(&orig, orig_idx, anchor, &anchor_idx)) {
                    has_anchor = true;
                    has_hint = true;
                }
            }
        } else {
            snprintf(err_buf, err_cap, "invalid hunk header: %.100s", line);
            coding_diff_lv_free(&orig);
            coding_diff_lv_free(&out);
            coding_diff_lv_free(&pl);
            return -1;
        }

        hunk_count++;
        pi++;
        size_t     hunk_start_pi = pi;
        coding_diff_line_vec_t expected = {0};
        while (pi < pl.count) {
            const char* hl = pl.lines[pi];
            if (strncmp(hl, "@@", 2) == 0 || strncmp(hl, "diff --git ", 11) == 0 ||
                strncmp(hl, "*** ", 4) == 0) {
                if (strcmp(hl, "*** End of File") == 0) {
                    pi++;
                    continue;
                }
                break;
            }
            if (hl[0] == '\\') {
                pi++;
                continue;
            }
            if (hl[0] == ' ' || hl[0] == '-') {
                coding_diff_lv_push(&expected, hl + 1, strlen(hl + 1));
            } else if (hl[0] == '+') {
                /* insertion only */
            } else if (hl[0] == '\0' && pi + 1 == pl.count) {
                break;
            } else {
                break;
            }
            pi++;
        }
        size_t hunk_end_pi = pi;

        size_t hint_idx = has_anchor ? anchor_idx : (has_hint ? (size_t)(old_start - 1) : orig_idx);
        size_t target_idx = orig_idx;
        if (!find_hunk_position(&orig, orig_idx, hint_idx, has_hint, &expected, &target_idx)) {
            if (has_hint && !has_anchor) {
                snprintf(err_buf, err_cap, "patch context mismatch near line %d", old_start);
            } else {
                snprintf(err_buf, err_cap, "patch context mismatch for hunk %d", hunk_count);
            }
            coding_diff_lv_free(&expected);
            coding_diff_lv_free(&orig);
            coding_diff_lv_free(&out);
            coding_diff_lv_free(&pl);
            return -1;
        }
        coding_diff_lv_free(&expected);

        while (orig_idx < target_idx) {
            coding_diff_lv_push(&out, orig.lines[orig_idx], strlen(orig.lines[orig_idx]));
            orig_idx++;
        }

        for (size_t hi = hunk_start_pi; hi < hunk_end_pi; hi++) {
            const char* hl = pl.lines[hi];
            if (hl[0] == '\\') {
                continue;
            }
            if (hl[0] == ' ') {
                if (orig_idx < orig.count) {
                    coding_diff_lv_push(&out, orig.lines[orig_idx], strlen(orig.lines[orig_idx]));
                } else {
                    coding_diff_lv_push(&out, hl + 1, strlen(hl + 1));
                }
                orig_idx++;
            } else if (hl[0] == '-') {
                orig_idx++;
            } else if (hl[0] == '+') {
                coding_diff_lv_push(&out, hl + 1, strlen(hl + 1));
            }
        }
    }

    if (hunk_count == 0) {
        snprintf(err_buf, err_cap, "patch contains no @@ unified diff hunks");
        coding_diff_lv_free(&orig);
        coding_diff_lv_free(&out);
        coding_diff_lv_free(&pl);
        return -1;
    }

    while (orig_idx < orig.count) {
        coding_diff_lv_push(&out, orig.lines[orig_idx], strlen(orig.lines[orig_idx]));
        orig_idx++;
    }

    bool keep_nl = trailing_nl || (out.count > 0 && strchr(patch, '\n') != NULL);
    *out_new_text = coding_tools_diff_priv_join_lines_ex(&out, keep_nl, had_crlf, out_new_len);
    coding_diff_lv_free(&orig);
    coding_diff_lv_free(&out);
    coding_diff_lv_free(&pl);
    return 0;
}
