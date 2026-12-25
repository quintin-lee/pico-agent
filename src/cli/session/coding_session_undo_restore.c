#include "cli/session/coding_session_undo_priv.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
pico_undo_pop_and_restore(pico_undo_stack_t* st,
                          char*              summary_buf,
                          size_t             summary_cap,
                          size_t*            out_history_len_before)
{
    if (summary_buf && summary_cap > 0) {
        summary_buf[0] = '\0';
    }
    if (!st || st->turn_count == 0) {
        return 0;
    }
    pico_undo_turn_t turn = st->turns[--st->turn_count];
    memset(&st->turns[st->turn_count], 0, sizeof(pico_undo_turn_t));

    if (out_history_len_before) {
        *out_history_len_before = turn.history_len_before;
    }

    int           restored = 0;
    bool          ghost_restored = false;
    pico_cs_buf_t sb = {0};
    if (turn.is_git_snapshot && turn.ghost_tree[0] && turn.workspace_root[0]) {
        char gsum[1024] = {0};
        int  gr = coding_session_undo_priv_git_restore_ghost_tree(
            turn.workspace_root, turn.ghost_tree, gsum, sizeof(gsum));
        if (gr >= 0) {
            restored = gr;
            ghost_restored = (gr > 0);
            if (gsum[0]) {
                pico_cs_buf_append(&sb, gsum);
            }
        }
    }
    for (size_t i = 0; !ghost_restored && i < turn.count; i++) {
        const pico_undo_file_t* f = &turn.files[i];
        bool                    ok = false;
        if (f->existed) {
            char dir_copy[PATH_MAX];
            snprintf(dir_copy, sizeof(dir_copy), "%s", f->abs_path);
            char* slash = strrchr(dir_copy, '/');
            if (slash && slash != dir_copy) {
                *slash = '\0';
                (void)pico_cs_ensure_dir_recursive(dir_copy, 0755);
            }
            ok = (pico_cs_write_file_atomic_mode(
                      f->abs_path, f->content ? f->content : "", f->content_len, f->mode) == 0);
        } else {
            if (unlink(f->abs_path) == 0 || errno == ENOENT) {
                ok = true;
            }
        }
        if (ok) {
            if (restored > 0) {
                pico_cs_buf_append(&sb, ", ");
            }
            pico_cs_buf_append(&sb, f->rel_path ? f->rel_path : f->abs_path);
            if (!f->existed) {
                pico_cs_buf_append(&sb, " (deleted)");
            }
            restored++;
        }
    }
    coding_session_undo_priv_turn_free(&turn);

    if (summary_buf && summary_cap > 0) {
        snprintf(summary_buf, summary_cap, "%s", sb.data ? sb.data : "");
    }
    free(sb.data);
    return restored;
}

int
pico_undo_rewind_to(pico_undo_stack_t* st,
                    size_t             target_count,
                    char*              summary_buf,
                    size_t             summary_cap,
                    size_t*            out_history_len_before)
{
    if (summary_buf && summary_cap > 0) {
        summary_buf[0] = '\0';
    }
    if (!st || target_count >= st->turn_count) {
        return 0;
    }
    int           total_restored = 0;
    pico_cs_buf_t sb = {0};
    while (st->turn_count > target_count) {
        char   step_sum[512] = {0};
        size_t hlen = 0;
        int    n = pico_undo_pop_and_restore(st, step_sum, sizeof(step_sum), &hlen);
        if (n > 0) {
            total_restored += n;
            if (step_sum[0]) {
                if (sb.len > 0) {
                    pico_cs_buf_append(&sb, ", ");
                }
                pico_cs_buf_append(&sb, step_sum);
            }
        }
        if (out_history_len_before) {
            *out_history_len_before = hlen;
        }
    }
    if (summary_buf && summary_cap > 0) {
        snprintf(summary_buf, summary_cap, "%s", sb.data ? sb.data : "");
    }
    free(sb.data);
    return total_restored;
}

void
pico_undo_format_touched_files(const pico_undo_stack_t* st, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!st || st->turn_count == 0) {
        return;
    }
    size_t pos = 0;
    for (size_t t = 0; t < st->turn_count; t++) {
        const pico_undo_turn_t* turn = &st->turns[t];
        for (size_t f = 0; f < turn->count; f++) {
            const char* rp = turn->files[f].rel_path;
            if (!rp || !rp[0]) {
                continue;
            }
            /* Skip duplicates */
            bool        dup = false;
            const char* p = out;
            size_t      rlen = strlen(rp);
            while (*p) {
                while (*p == ',' || *p == ' ') {
                    p++;
                }
                const char* sep = strchr(p, ',');
                size_t      tok_len = sep ? (size_t)(sep - p) : strlen(p);
                if (tok_len == rlen && strncmp(p, rp, rlen) == 0) {
                    dup = true;
                    break;
                }
                p = sep ? sep + 1 : p + tok_len;
            }
            if (dup) {
                continue;
            }
            size_t need = (pos > 0 ? 2 : 0) + rlen;
            if (pos + need + 1 >= cap) {
                return;
            }
            if (pos > 0) {
                out[pos++] = ',';
                out[pos++] = ' ';
            }
            memcpy(out + pos, rp, rlen);
            pos += rlen;
            out[pos] = '\0';
        }
    }
}

csilk_json_t*
pico_undo_checkpoints_to_json(const pico_undo_stack_t* st)
{
    csilk_json_t* arr = csilk_json_array();
    if (!st || !arr) {
        return arr;
    }
    for (size_t i = 0; i < st->turn_count; i++) {
        const pico_undo_turn_t* t = &st->turns[i];
        if (!t->is_git_snapshot || !t->ghost_tree[0]) {
            continue;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "ghost_tree", t->ghost_tree);
        csilk_json_add_string(o, "workspace_root", t->workspace_root);
        csilk_json_add_string(o, "label", t->label);
        csilk_json_add_number(o, "history_len_before", (double)t->history_len_before);
        csilk_json_array_append(arr, o);
    }
    return arr;
}

int
pico_undo_checkpoints_from_json(pico_undo_stack_t* st, const csilk_json_t* arr)
{
    if (!st || !arr || !csilk_json_is_array(arr)) {
        return 0;
    }
    int    loaded = 0;
    size_t n = csilk_json_array_size(arr);
    for (size_t i = 0; i < n && st->turn_count < PICO_UNDO_MAX_TURNS; i++) {
        const csilk_json_t* o = csilk_json_array_get(arr, i);
        if (!o || !csilk_json_is_object(o)) {
            continue;
        }
        const char* sha = csilk_json_get_string(o, "ghost_tree");
        const char* ws = csilk_json_get_string(o, "workspace_root");
        const char* lbl = csilk_json_get_string(o, "label");
        if (!sha || !coding_session_undo_priv_git_is_valid_sha40(sha) || !ws || !ws[0]) {
            continue;
        }
        pico_undo_turn_t* t = &st->turns[st->turn_count++];
        memset(t, 0, sizeof(*t));
        t->is_git_snapshot = true;
        snprintf(t->ghost_tree, sizeof(t->ghost_tree), "%s", sha);
        snprintf(t->workspace_root, sizeof(t->workspace_root), "%s", ws);
        if (lbl) {
            snprintf(t->label, sizeof(t->label), "%s", lbl);
        }
        int64_t hl = csilk_json_as_int64(csilk_json_get(o, "history_len_before"), 0);
        t->history_len_before = (hl > 0) ? (size_t)hl : 0;
        loaded++;
    }
    return loaded;
}
