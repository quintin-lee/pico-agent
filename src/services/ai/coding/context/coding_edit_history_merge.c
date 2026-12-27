/**
 * @file coding_edit_history_merge.c
 * @brief Line-based 3-way merge for stale-patch rebase (base/snapshot vs
 *        current vs patch-applied). Uses prefix/suffix trimming plus a bounded
 *        LCS diff; large regions fall back to a single replace hunk.
 */
#include "services/ai/coding/context/coding_edit_history_priv.h"
#include "services/ai/coding/tools/coding_tools_diff_priv.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define EH_LCS_CELL_LIMIT 2000000u

typedef struct {
    size_t b_start; /* base line index */
    size_t b_len;   /* base lines consumed (0 = pure insert) */
    size_t t_start; /* target line index */
    size_t t_len;   /* target lines produced (0 = pure delete) */
} eh_hunk_t;

typedef struct {
    eh_hunk_t* items;
    size_t     count;
    size_t     cap;
} eh_hunk_list_t;

static bool
eh_line_eq(const coding_diff_line_vec_t* a, size_t ai, const coding_diff_line_vec_t* b, size_t bi)
{
    return strcmp(a->lines[ai], b->lines[bi]) == 0;
}

static bool
eh_hunk_list_push(eh_hunk_list_t* list, eh_hunk_t h)
{
    if (list->count == list->cap) {
        size_t ncap = list->cap ? list->cap * 2 : 16;
        eh_hunk_t* ni = (eh_hunk_t*)realloc(list->items, sizeof(eh_hunk_t) * ncap);
        if (!ni) {
            return false;
        }
        list->items = ni;
        list->cap = ncap;
    }
    list->items[list->count++] = h;
    return true;
}

static void
eh_hunk_list_free(eh_hunk_list_t* list)
{
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

/* LCS edit script ops (reverse-built, then replayed forward). */
typedef struct {
    bool equal;
    bool is_insert;
    size_t base;
    size_t target;
} eh_op_t;

/* Diff base[a0..a0+nb) against target[t0..t0+nt) into hunks. */
static bool
eh_diff_range(const coding_diff_line_vec_t* base,
              size_t                        a0,
              size_t                        nb,
              const coding_diff_line_vec_t* target,
              size_t                        t0,
              size_t                        nt,
              eh_hunk_list_t*               out)
{
    if (nb == 0 && nt == 0) {
        return true;
    }
    if (nb == 0 || nt == 0) {
        eh_hunk_t h = {a0, nb, t0, nt};
        return eh_hunk_list_push(out, h);
    }

    /* Fallback: single replace hunk when LCS would be too large. */
    if (nb != 0 && nt > EH_LCS_CELL_LIMIT / nb) {
        eh_hunk_t h = {a0, nb, t0, nt};
        return eh_hunk_list_push(out, h);
    }

    size_t* dp = (size_t*)calloc((nb + 1) * (nt + 1), sizeof(size_t));
    if (!dp) {
        eh_hunk_t h = {a0, nb, t0, nt};
        return eh_hunk_list_push(out, h);
    }
    for (size_t i = 1; i <= nb; i++) {
        for (size_t j = 1; j <= nt; j++) {
            if (eh_line_eq(base, a0 + i - 1, target, t0 + j - 1)) {
                dp[i * (nt + 1) + j] = dp[(i - 1) * (nt + 1) + (j - 1)] + 1;
            } else {
                size_t up = dp[(i - 1) * (nt + 1) + j];
                size_t left = dp[i * (nt + 1) + (j - 1)];
                dp[i * (nt + 1) + j] = up >= left ? up : left;
            }
        }
    }

    /* Backtrack to collect ops in reverse, then replay forward. */
    eh_op_t* ops = (eh_op_t*)malloc(sizeof(eh_op_t) * (nb + nt));
    if (!ops) {
        free(dp);
        eh_hunk_t h = {a0, nb, t0, nt};
        return eh_hunk_list_push(out, h);
    }
    size_t   nops = 0;
    size_t   i = nb;
    size_t   j = nt;
    while (i > 0 || j > 0) {
        if (i > 0 && j > 0 && eh_line_eq(base, a0 + i - 1, target, t0 + j - 1)) {
            ops[nops++] = (eh_op_t){.equal = true, .is_insert = false, .base = i - 1, .target = j - 1};
            i--;
            j--;
        } else if (i > 0 && (j == 0 || dp[(i - 1) * (nt + 1) + j] >= dp[i * (nt + 1) + (j - 1)])) {
            ops[nops++] = (eh_op_t){.equal = false, .is_insert = false, .base = i - 1, .target = j};
            i--;
        } else {
            ops[nops++] = (eh_op_t){.equal = false, .is_insert = true, .base = i, .target = j - 1};
            j--;
        }
    }
    free(dp);

    /* ops are reverse-ordered; replay forward to build hunks. */
    bool     have_hunk = false;
    eh_hunk_t cur = {0};
    size_t   deletes = 0;
    size_t   inserts = 0;
    for (size_t k = nops; k-- > 0;) {
        eh_op_t* op = &ops[k];
        if (op->equal) {
            if (have_hunk) {
                cur.b_len = deletes;
                cur.t_len = inserts;
                if (!eh_hunk_list_push(out, cur)) {
                    free(ops);
                    return false;
                }
                have_hunk = false;
            }
        } else {
            if (!have_hunk) {
                have_hunk = true;
                cur.b_start = a0 + op->base;
                cur.t_start = t0 + op->target;
                deletes = 0;
                inserts = 0;
            }
            if (op->is_insert) {
                inserts++;
            } else {
                deletes++;
            }
        }
    }
    if (have_hunk) {
        cur.b_len = deletes;
        cur.t_len = inserts;
        if (!eh_hunk_list_push(out, cur)) {
            free(ops);
            return false;
        }
    }
    free(ops);
    return true;
}

static bool
eh_diff_hunks(const coding_diff_line_vec_t* base,
              const coding_diff_line_vec_t* target,
              eh_hunk_list_t*               out)
{
    memset(out, 0, sizeof(*out));
    size_t bn = base->count;
    size_t tn = target->count;
    size_t pre = 0;
    while (pre < bn && pre < tn && eh_line_eq(base, pre, target, pre)) {
        pre++;
    }
    size_t suf = 0;
    while (suf < bn - pre && suf < tn - pre &&
           eh_line_eq(base, bn - 1 - suf, target, tn - 1 - suf)) {
        suf++;
    }
    size_t nb = bn - pre - suf;
    size_t nt = tn - pre - suf;
    return eh_diff_range(base, pre, nb, target, pre, nt, out);
}

static bool
eh_hunks_overlap(const eh_hunk_t* a, const eh_hunk_t* b)
{
    size_t a0 = a->b_start;
    size_t a1 = a->b_start + a->b_len;
    size_t b0 = b->b_start;
    size_t b1 = b->b_start + b->b_len;
    if (a->b_len == 0 && b->b_len == 0) {
        return a0 == b0;
    }
    if (a->b_len == 0) {
        return b0 < a0 && a0 < b1;
    }
    if (b->b_len == 0) {
        return a0 < b0 && b0 < a1;
    }
    return a0 < b1 && b0 < a1;
}

static bool
eh_hunks_identical(const eh_hunk_t* a,
                   const eh_hunk_t* b,
                   const coding_diff_line_vec_t* la,
                   const coding_diff_line_vec_t* lb)
{
    if (a->b_start != b->b_start || a->b_len != b->b_len || a->t_len != b->t_len) {
        return false;
    }
    for (size_t k = 0; k < a->t_len; k++) {
        if (strcmp(la->lines[a->t_start + k], lb->lines[b->t_start + k]) != 0) {
            return false;
        }
    }
    return true;
}

static bool
eh_emit_line(coding_diff_line_vec_t* out, const char* s)
{
    return coding_diff_lv_push(out, s, strlen(s));
}

bool
coding_edit_history_merge3(const char* base,
                           size_t      base_len,
                           const char* local,
                           size_t      local_len,
                           const char* theirs,
                           size_t      theirs_len,
                           char**      out,
                           size_t*     out_len)
{
    (void)base_len;
    (void)local_len;
    (void)theirs_len;
    if (!base || !local || !theirs || !out || !out_len) {
        return false;
    }
    *out = NULL;
    *out_len = 0;

    bool local_nl = false;
    bool theirs_nl = false;
    coding_diff_line_vec_t bl = coding_diff_split_lines(base, NULL);
    coding_diff_line_vec_t ll = coding_diff_split_lines(local, &local_nl);
    coding_diff_line_vec_t tl = coding_diff_split_lines(theirs, &theirs_nl);

    eh_hunk_list_t hl = {0};
    eh_hunk_list_t ht = {0};
    bool            ok = eh_diff_hunks(&bl, &ll, &hl) && eh_diff_hunks(&bl, &tl, &ht);

    coding_diff_line_vec_t merged = {0};
    if (ok) {
        size_t il = 0;
        size_t it = 0;
        size_t pos = 0;
        ok = true;
        while ((il < hl.count || it < ht.count) && ok) {
            if (il < hl.count && it < ht.count && eh_hunks_overlap(&hl.items[il], &ht.items[it])) {
                if (!eh_hunks_identical(&hl.items[il], &ht.items[it], &ll, &tl)) {
                    ok = false;
                    break;
                }
                for (size_t k = pos; k < hl.items[il].b_start; k++) {
                    ok = eh_emit_line(&merged, bl.lines[k]);
                    if (!ok) break;
                }
                for (size_t k = 0; k < hl.items[il].t_len; k++) {
                    ok = eh_emit_line(&merged, ll.lines[hl.items[il].t_start + k]);
                    if (!ok) break;
                }
                pos = hl.items[il].b_start + hl.items[il].b_len;
                il++;
                it++;
                continue;
            }
            const eh_hunk_t* h;
            const coding_diff_line_vec_t* src;
            if (it >= ht.count || (il < hl.count && hl.items[il].b_start <= ht.items[it].b_start)) {
                h = &hl.items[il];
                src = &ll;
                il++;
            } else {
                h = &ht.items[it];
                src = &tl;
                it++;
            }
            for (size_t k = pos; k < h->b_start; k++) {
                ok = eh_emit_line(&merged, bl.lines[k]);
                if (!ok) break;
            }
            for (size_t k = 0; k < h->t_len; k++) {
                ok = eh_emit_line(&merged, src->lines[h->t_start + k]);
                if (!ok) break;
            }
            pos = h->b_start + h->b_len;
        }
        if (ok) {
            for (size_t k = pos; k < bl.count; k++) {
                ok = eh_emit_line(&merged, bl.lines[k]);
                if (!ok) break;
            }
        }
    }

    char* result = NULL;
    if (ok) {
        bool trailing = local_nl;
        if (!trailing && ll.count == 0) {
            trailing = theirs_nl;
        }
        result = coding_diff_join_lines(&merged, trailing, out_len);
        if (result) {
            *out = result;
        }
    }

    eh_hunk_list_free(&hl);
    eh_hunk_list_free(&ht);
    coding_diff_lv_free(&bl);
    coding_diff_lv_free(&ll);
    coding_diff_lv_free(&tl);
    coding_diff_lv_free(&merged);
    return result != NULL;
}
