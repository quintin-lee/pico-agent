#include "services/ai/coding/compact/coding_compact_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* Tier 1: Tool-aware micro-compaction (older tool outputs)                   */
/* -------------------------------------------------------------------------- */

static bool
is_micro_compacted(const char* content)
{
    return content && strncmp(content, "[micro-compacted tool output:", 29) == 0;
}

static const char*
resolve_tool_name_ai(const csilk_ai_message_t* msgs, size_t idx)
{
    if (!msgs || !msgs[idx].tool_call_id || !msgs[idx].tool_call_id[0]) {
        return NULL;
    }
    const char* tcid = msgs[idx].tool_call_id;
    size_t      floor_idx = (idx > 16) ? (idx - 16) : 0;
    for (size_t k = idx; k > floor_idx; k--) {
        const csilk_ai_message_t* m = &msgs[k - 1];
        if (!m->tool_calls || m->tool_call_count == 0) {
            continue;
        }
        for (size_t j = 0; j < m->tool_call_count; j++) {
            if (m->tool_calls[j].id && strcmp(m->tool_calls[j].id, tcid) == 0 &&
                m->tool_calls[j].name && m->tool_calls[j].name[0]) {
                return m->tool_calls[j].name;
            }
        }
    }
    return NULL;
}

static const char*
resolve_tool_name_json(const csilk_json_t* old, size_t idx)
{
    if (!old) {
        return NULL;
    }
    const csilk_json_t* cur = csilk_json_array_get(old, idx);
    if (cur) {
        const char* direct = csilk_json_get_string(cur, "name");
        if (direct && direct[0]) {
            return direct;
        }
    }
    const char* tcid = cur ? csilk_json_get_string(cur, "tool_call_id") : NULL;
    if (!tcid || !tcid[0]) {
        return NULL;
    }
    size_t floor_idx = (idx > 16) ? (idx - 16) : 0;
    for (size_t k = idx; k > floor_idx; k--) {
        const csilk_json_t* m = csilk_json_array_get(old, k - 1);
        const csilk_json_t* tcs = m ? csilk_json_get_array(m, "tool_calls") : NULL;
        if (!tcs || !csilk_json_is_array(tcs)) {
            continue;
        }
        size_t tn = csilk_json_array_size(tcs);
        for (size_t j = 0; j < tn; j++) {
            const csilk_json_t* tc = csilk_json_array_get(tcs, j);
            if (!tc) {
                continue;
            }
            const char* id = csilk_json_get_string(tc, "id");
            if (!id || strcmp(id, tcid) != 0) {
                continue;
            }
            const char* nm = csilk_json_get_string(tc, "name");
            if (!nm) {
                const csilk_json_t* fn = csilk_json_get_object(tc, "function");
                nm = fn ? csilk_json_get_string(fn, "name") : NULL;
            }
            if (nm && nm[0]) {
                return nm;
            }
        }
    }
    return NULL;
}

static void
meta_append_sep(char* meta, size_t cap, size_t* pos, const char* part)
{
    if (!meta || !pos || !part || !part[0] || *pos + 4 >= cap) {
        return;
    }
    int n = snprintf(meta + *pos, cap - *pos, "%s%s", (*pos > 0) ? "; " : "", part);
    if (n > 0) {
        size_t adv = (size_t)n;
        *pos = (*pos + adv < cap) ? (*pos + adv) : (cap - 1);
    }
}

static bool
inspect_tool_json_meta(const char* tool_name,
                       const char* content,
                       size_t      len,
                       char*       meta_out,
                       size_t      meta_cap)
{
    meta_out[0] = '\0';
    size_t pos = 0;
    bool   is_error = false;

    if (tool_name && tool_name[0]) {
        char tb[64];
        snprintf(tb, sizeof(tb), "%.48s", tool_name);
        meta_append_sep(meta_out, meta_cap, &pos, tb);
    }

    const char* p = content;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p == '{' && len <= 512 * 1024) {
        csilk_json_t* obj = csilk_json_parse(content);
        if (obj && csilk_json_is_object(obj)) {
            const char* fp = csilk_json_get_string(obj, "path");
            if (!fp || !fp[0]) {
                fp = csilk_json_get_string(obj, "file_path");
            }
            if (fp && fp[0]) {
                char psnip[84];
                char ptag[96];
                coding_compact_sanitize_snippet(fp, 80, psnip, sizeof(psnip));
                if (psnip[0]) {
                    snprintf(ptag, sizeof(ptag), "path=%s", psnip);
                    meta_append_sep(meta_out, meta_cap, &pos, ptag);
                }
            }

            const csilk_json_t* ok_n = csilk_json_get(obj, "ok");
            if (ok_n && csilk_json_is_bool(ok_n)) {
                bool okv = csilk_json_bool_value(ok_n);
                meta_append_sep(meta_out, meta_cap, &pos, okv ? "ok=true" : "ok=false");
                if (!okv) {
                    is_error = true;
                }
            }

            const csilk_json_t* ec_n = csilk_json_get(obj, "exit_code");
            if (ec_n && csilk_json_is_number(ec_n)) {
                int ec = (int)csilk_json_number_value(ec_n);
                char ecb[32];
                snprintf(ecb, sizeof(ecb), "exit_code=%d", ec);
                meta_append_sep(meta_out, meta_cap, &pos, ecb);
                if (ec != 0) {
                    is_error = true;
                }
            }

            const csilk_json_t* la_n = csilk_json_get(obj, "lines_added");
            const csilk_json_t* lr_n = csilk_json_get(obj, "lines_removed");
            if ((la_n && csilk_json_is_number(la_n)) || (lr_n && csilk_json_is_number(lr_n))) {
                int la = (la_n && csilk_json_is_number(la_n)) ? (int)csilk_json_number_value(la_n) : 0;
                int lr = (lr_n && csilk_json_is_number(lr_n)) ? (int)csilk_json_number_value(lr_n) : 0;
                char db[32];
                snprintf(db, sizeof(db), "+%d/-%d", la, lr);
                meta_append_sep(meta_out, meta_cap, &pos, db);
            }

            const char* err_s = csilk_json_get_string(obj, "error");
            if (err_s && err_s[0]) {
                is_error = true;
                char esnip[104];
                char etag[116];
                coding_compact_sanitize_snippet(err_s, 96, esnip, sizeof(esnip));
                if (esnip[0]) {
                    snprintf(etag, sizeof(etag), "err=%s", esnip);
                    meta_append_sep(meta_out, meta_cap, &pos, etag);
                }
            }
        }
        csilk_json_free(obj);
    }

    return is_error;
}

static char*
make_micro_compact_stub_ex(const char* tool_name, const char* content, size_t len)
{
    char meta[300];
    bool is_error = inspect_tool_json_meta(tool_name, content, len, meta, sizeof(meta));

    size_t head_max = is_error ? 260 : 180;
    size_t tail_max = is_error ? 160 : 64;
    size_t min_len_for_tail = is_error ? 420 : 480;

    char   preview[280];
    size_t plen = coding_compact_utf8_safe_prefix_len(content, head_max);
    memcpy(preview, content, plen);
    preview[plen] = '\0';
    for (size_t k = 0; k < plen; k++) {
        if (preview[k] == '\n' || preview[k] == '\r') {
            preview[k] = ' ';
        }
    }

    char tail_snip[180] = {0};
    if (len > min_len_for_tail) {
        size_t toff = coding_compact_utf8_safe_suffix_offset(content, len, tail_max);
        size_t tlen = len - toff;
        if (tlen > sizeof(tail_snip) - 1) {
            tlen = sizeof(tail_snip) - 1;
        }
        memcpy(tail_snip, content + toff, tlen);
        tail_snip[tlen] = '\0';
        for (size_t k = 0; k < tlen; k++) {
            if (tail_snip[k] == '\n' || tail_snip[k] == '\r') {
                tail_snip[k] = ' ';
            }
        }
    }

    char meta_part[320] = {0};
    if (meta[0]) {
        snprintf(meta_part, sizeof(meta_part), " (%s)", meta);
    }

    size_t cap = 1024;
    char*  stub = (char*)malloc(cap);
    if (!stub) {
        return NULL;
    }
    if (tail_snip[0]) {
        snprintf(stub,
                 cap,
                 "[micro-compacted tool output: %zu bytes%s; head: %s ... tail: %s]",
                 len,
                 meta_part,
                 preview,
                 tail_snip);
    } else {
        snprintf(stub,
                 cap,
                 "[micro-compacted tool output: %zu bytes%s; preview: %s...]",
                 len,
                 meta_part,
                 preview);
    }
    return stub;
}

size_t
coding_compact_micro_ai_messages(csilk_ai_message_t* msgs,
                                 size_t              mc,
                                 size_t              keep_recent_msgs,
                                 size_t              min_bytes_to_prune,
                                 size_t*             out_bytes_saved)
{
    if (out_bytes_saved) {
        *out_bytes_saved = 0;
    }
    if (!msgs || mc == 0 || mc <= keep_recent_msgs) {
        return 0;
    }
    if (min_bytes_to_prune < 256) {
        min_bytes_to_prune = 256;
    }
    size_t prune_end = mc - keep_recent_msgs;
    size_t pruned = 0;
    size_t saved = 0;

    for (size_t i = 0; i < prune_end; i++) {
        if (!msgs[i].role || strcmp(msgs[i].role, "tool") != 0 || !msgs[i].content) {
            continue;
        }
        if (is_micro_compacted(msgs[i].content)) {
            continue;
        }
        size_t len = strlen(msgs[i].content);
        if (len <= min_bytes_to_prune) {
            continue;
        }
        const char* tname = resolve_tool_name_ai(msgs, i);
        char*       stub = make_micro_compact_stub_ex(tname, msgs[i].content, len);
        if (!stub) {
            continue;
        }
        size_t slen = strlen(stub);
        if (slen >= len) {
            free(stub);
            continue;
        }
        free((void*)msgs[i].content);
        msgs[i].content = stub;
        saved += (len - slen);
        pruned++;
    }
    if (out_bytes_saved) {
        *out_bytes_saved = saved;
    }
    return pruned;
}

static csilk_json_t*
clone_json_msg_with_content(const csilk_json_t* src, const char* new_content)
{
    csilk_json_t* dst = csilk_json_object();
    if (!dst) {
        return NULL;
    }
    const char* role = csilk_json_get_string(src, "role");
    csilk_json_add_string(dst, "role", role ? role : "tool");
    csilk_json_add_string(dst, "content", new_content ? new_content : "");
    const char* tcid = csilk_json_get_string(src, "tool_call_id");
    if (tcid) {
        csilk_json_add_string(dst, "tool_call_id", tcid);
    }
    const char* name = csilk_json_get_string(src, "name");
    if (name) {
        csilk_json_add_string(dst, "name", name);
    }
    return dst;
}

size_t
coding_compact_micro_history(csilk_json_t** history_ptr,
                             size_t         keep_recent_msgs,
                             size_t         min_bytes_to_prune,
                             size_t*        out_bytes_saved)
{
    if (out_bytes_saved) {
        *out_bytes_saved = 0;
    }
    if (!history_ptr || !*history_ptr || !csilk_json_is_array(*history_ptr)) {
        return 0;
    }
    csilk_json_t* old = *history_ptr;
    size_t        n = csilk_json_array_size(old);
    if (n <= keep_recent_msgs) {
        return 0;
    }
    if (min_bytes_to_prune < 256) {
        min_bytes_to_prune = 256;
    }
    size_t prune_end = n - keep_recent_msgs;
    size_t pruned = 0;
    size_t saved = 0;

    bool any = false;
    for (size_t i = 0; i < prune_end; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        const char*         role = m ? csilk_json_get_string(m, "role") : NULL;
        const char*         content = m ? csilk_json_get_string(m, "content") : NULL;
        if (role && strcmp(role, "tool") == 0 && content && !is_micro_compacted(content) &&
            strlen(content) > min_bytes_to_prune) {
            any = true;
            break;
        }
    }
    if (!any) {
        return 0;
    }

    csilk_json_t* next = csilk_json_array();
    if (!next) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        if (!m) {
            continue;
        }
        if (i < prune_end) {
            const char* role = csilk_json_get_string(m, "role");
            const char* content = csilk_json_get_string(m, "content");
            if (role && strcmp(role, "tool") == 0 && content && !is_micro_compacted(content)) {
                size_t len = strlen(content);
                if (len > min_bytes_to_prune) {
                    const char* tname = resolve_tool_name_json(old, i);
                    char*       stub = make_micro_compact_stub_ex(tname, content, len);
                    if (stub && strlen(stub) < len) {
                        csilk_json_t* rep = clone_json_msg_with_content(m, stub);
                        if (rep) {
                            csilk_json_array_append(next, rep);
                            saved += (len - strlen(stub));
                            pruned++;
                            free(stub);
                            continue;
                        }
                    }
                    free(stub);
                }
            }
        }
        csilk_json_t* cp = csilk_json_copy(m);
        if (cp) {
            csilk_json_array_append(next, cp);
        }
    }
    csilk_json_free(old);
    *history_ptr = next;
    if (out_bytes_saved) {
        *out_bytes_saved = saved;
    }
    return pruned;
}
