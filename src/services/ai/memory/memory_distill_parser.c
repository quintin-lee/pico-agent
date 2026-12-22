#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/memory_distill_internal.h"
#include "common/db.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "services/ai/memory/memory_ranker.h"
#include "services/ai/memory/user_memory.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t
utf8_safe_prefix_len(const char* buf, size_t len)
{
    if (!buf || len == 0) {
        return 0;
    }
    size_t i = len;
    while (i > 0 && ((unsigned char)buf[i - 1] & 0xC0) == 0x80) {
        i--;
    }
    if (i < len) {
        if (i == 0) {
            return 0;
        }
        unsigned char lead = (unsigned char)buf[i - 1];
        size_t        expected = 1;
        if ((lead & 0xE0) == 0xC0) {
            expected = 2;
        } else if ((lead & 0xF0) == 0xE0) {
            expected = 3;
        } else if ((lead & 0xF8) == 0xF0) {
            expected = 4;
        }
        if (len - (i - 1) < expected) {
            return i - 1;
        }
        return len;
    }
    if ((unsigned char)buf[len - 1] >= 0xC0) {
        return len - 1;
    }
    return len;
}

void
mf_memory_distill_utf8_copy_safe(char* dst, size_t dst_sz, const char* src, size_t max_bytes)
{
    if (!dst || dst_sz == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src || !src[0]) {
        return;
    }
    size_t cap = (max_bytes < dst_sz - 1) ? max_bytes : (dst_sz - 1);
    size_t len = strnlen(src, cap);
    len = utf8_safe_prefix_len(src, len);
    memcpy(dst, src, len);
    dst[len] = '\0';
}

csilk_json_t*
ai_memory_distill_parse_response(const char* raw_text)
{
    if (!raw_text || !raw_text[0]) {
        return NULL;
    }
    const char* lb = strchr(raw_text, '[');
    const char* rb = strrchr(raw_text, ']');
    if (!lb || !rb || rb <= lb) {
        return NULL;
    }
    size_t len = (size_t)(rb - lb + 1);
    if (len > 16384) {
        return NULL;
    }
    char* slice = (char*)malloc(len + 1);
    if (!slice) {
        return NULL;
    }
    memcpy(slice, lb, len);
    slice[len] = '\0';

    csilk_json_t* parsed = csilk_json_parse(slice);
    free(slice);
    if (!parsed || !csilk_json_is_array(parsed)) {
        if (parsed) {
            csilk_json_free(parsed);
        }
        return NULL;
    }

    csilk_json_t* out = csilk_json_array();
    size_t        n = csilk_json_array_size(parsed);
    for (size_t i = 0; i < n && csilk_json_array_size(out) < 3; i++) {
        const csilk_json_t* it = csilk_json_array_get(parsed, i);
        if (!it || !csilk_json_is_object(it)) {
            continue;
        }
        const char*         kind = csilk_json_get_string(it, "kind");
        const char*         op = csilk_json_get_string(it, "op");
        const char*         content = csilk_json_get_string(it, "content");
        const char*         title = csilk_json_get_string(it, "title");
        const char*         mkey = csilk_json_get_string(it, "memory_key");
        const char*         evidence = csilk_json_get_string(it, "evidence");
        const char*         exp = csilk_json_get_string(it, "expires_at");
        const csilk_json_t* conf_node = csilk_json_get(it, "confidence");
        if (conf_node && csilk_json_is_number(conf_node) &&
            csilk_json_number_value(conf_node) < 0.5) {
            continue;
        }
        if (!ai_user_memory_validate_kind(kind) || !content || !content[0]) {
            continue;
        }
        const char* norm_op = "create";
        if (op && (strcmp(op, "update") == 0 || strcmp(op, "conflict") == 0)) {
            norm_op = op;
        }
        char clean_content[960], clean_title[200], norm_key[72], clean_ev[180];
        ai_user_memory_sanitize_text(content, clean_content, sizeof(clean_content));
        if (!clean_content[0]) {
            continue;
        }
        ai_user_memory_sanitize_text(title ? title : "", clean_title, sizeof(clean_title));
        ai_user_memory_sanitize_text(evidence ? evidence : "", clean_ev, sizeof(clean_ev));
        ai_user_memory_normalize_key(
            mkey, clean_title[0] ? clean_title : clean_content, norm_key, sizeof(norm_key));

        csilk_json_t* obj = csilk_json_object();
        csilk_json_add_string(obj, "kind", kind);
        csilk_json_add_string(obj, "op", norm_op);
        csilk_json_add_string(obj, "memory_key", norm_key);
        csilk_json_add_string(obj, "title", clean_title);
        csilk_json_add_string(obj, "content", clean_content);
        csilk_json_add_string(obj, "evidence", clean_ev);
        csilk_json_add_string(obj, "expires_at", (exp && strlen(exp) >= 10) ? exp : "");
        csilk_json_array_append(out, obj);
    }
    csilk_json_free(parsed);
    if (csilk_json_array_size(out) == 0) {
        csilk_json_free(out);
        return NULL;
    }
    return out;
}

static bool
list_has_lexical_dup(const csilk_json_t* list, const char* cand_text, double threshold)
{
    if (!list || !csilk_json_is_array(list) || !cand_text || !cand_text[0]) {
        return false;
    }
    size_t cnt = csilk_json_array_size(list);
    for (size_t i = 0; i < cnt; i++) {
        const csilk_json_t* row = csilk_json_array_get(list, i);
        if (!row) {
            continue;
        }
        const char* rt = csilk_json_get_string(row, "title");
        const char* rc = csilk_json_get_string(row, "content");
        char        row_text[1200];
        snprintf(row_text, sizeof(row_text), "%s %s", rt ? rt : "", rc ? rc : "");
        if (ai_memory_lexical_overlap(cand_text, row_text) >= threshold) {
            return true;
        }
    }
    return false;
}

static void
format_distill_content(const char* raw_content, const char* evidence, char* out, size_t out_sz)
{
    if (!out || out_sz == 0) {
        return;
    }
    if (evidence && evidence[0]) {
        char combined[1180];
        snprintf(combined, sizeof(combined), "%s (依据: %s)", raw_content ? raw_content : "", evidence);
        mf_memory_distill_utf8_copy_safe(out, out_sz, combined, out_sz - 1);
    } else {
        mf_memory_distill_utf8_copy_safe(
            out, out_sz, raw_content ? raw_content : "", out_sz - 1);
    }
}

void
mf_memory_distill_flush_items(csilk_db_pool_t*               pool,
                              int64_t             user_id,
                              int64_t             session_id,
                              int64_t             ledger_id,
                              const csilk_json_t* items)
{
    if (!pool || !items || !csilk_json_is_array(items)) {
        return;
    }
    csilk_json_t* cur_active =
        mf_ai_memory_repo_list_ex(pool, user_id, ledger_id, true, true, NULL, "active", NULL);
    csilk_json_t* cur_cands =
        mf_ai_memory_repo_list_ex(pool, user_id, 0, true, true, NULL, "candidate", NULL);
    size_t cand_cnt = cur_cands ? csilk_json_array_size(cur_cands) : 0;

    size_t n = csilk_json_array_size(items);
    for (size_t k = 0; k < n && cand_cnt < MF_AI_MEMORY_MAX_CANDIDATES_PER_USER; k++) {
        const csilk_json_t* it = csilk_json_array_get(items, k);
        const char*         mkey = it ? csilk_json_get_string(it, "memory_key") : NULL;
        const char*         op = it ? csilk_json_get_string(it, "op") : NULL;
        const char*         title = it ? csilk_json_get_string(it, "title") : NULL;
        const char*         content = it ? csilk_json_get_string(it, "content") : NULL;
        const char*         evidence = it ? csilk_json_get_string(it, "evidence") : NULL;
        if (!mkey || !mkey[0] || !content || !content[0]) {
            continue;
        }

        char cand_text[1200];
        snprintf(cand_text, sizeof(cand_text), "%s %s", title ? title : "", content);
        bool is_upd = (op && (strcmp(op, "update") == 0 || strcmp(op, "conflict") == 0));

        char final_key[72];
        char final_title[200];
        char final_content[960];

        if (is_upd) {
            csilk_json_t* dup = mf_ai_memory_repo_find_by_key(pool, user_id, ledger_id, mkey);
            if (!dup && ledger_id > 0) {
                dup = mf_ai_memory_repo_find_by_key(pool, user_id, 0, mkey);
            }
            if (dup) {
                bool skip_upd = (db_get_int(dup, "locked") == 1);
                if (!skip_upd) {
                    const char* dt = csilk_json_get_string(dup, "title");
                    const char* dc = csilk_json_get_string(dup, "content");
                    char        dup_text[1200];
                    snprintf(dup_text, sizeof(dup_text), "%s %s", dt ? dt : "", dc ? dc : "");
                    if (ai_memory_lexical_overlap(cand_text, dup_text) >= 0.75) {
                        skip_upd = true;
                    }
                }
                csilk_json_free(dup);
                if (skip_upd) {
                    continue;
                }
            }
            char raw_upd[96];
            snprintf(raw_upd, sizeof(raw_upd), "upd_%s", mkey);
            ai_user_memory_normalize_key(raw_upd, NULL, final_key, sizeof(final_key));
            csilk_json_t* dup_cand =
                mf_ai_memory_repo_find_by_key(pool, user_id, ledger_id, final_key);
            if (!dup_cand && ledger_id > 0) {
                dup_cand = mf_ai_memory_repo_find_by_key(pool, user_id, 0, final_key);
            }
            if (dup_cand) {
                csilk_json_free(dup_cand);
                continue;
            }
            if (list_has_lexical_dup(cur_cands, cand_text, 0.72)) {
                continue;
            }
            const char* prefix =
                (strcmp(op, "conflict") == 0) ? "[冲突待确认] " : "[更新建议] ";
            char titled[240];
            snprintf(titled, sizeof(titled), "%s%s", prefix, (title && title[0]) ? title : mkey);
            mf_memory_distill_utf8_copy_safe(
                final_title, sizeof(final_title), titled, sizeof(final_title) - 1);
        } else {
            csilk_json_t* dup = mf_ai_memory_repo_find_by_key(pool, user_id, ledger_id, mkey);
            if (!dup && ledger_id > 0) {
                dup = mf_ai_memory_repo_find_by_key(pool, user_id, 0, mkey);
            }
            if (dup) {
                csilk_json_free(dup);
                continue;
            }
            if (list_has_lexical_dup(cur_active, cand_text, 0.72) ||
                list_has_lexical_dup(cur_cands, cand_text, 0.72)) {
                continue;
            }
            snprintf(final_key, sizeof(final_key), "%s", mkey);
            mf_memory_distill_utf8_copy_safe(
                final_title, sizeof(final_title), title ? title : "", sizeof(final_title) - 1);
        }

        format_distill_content(content, evidence, final_content, sizeof(final_content));

        int64_t new_id = 0;
        if (mf_ai_memory_repo_upsert_ex(pool,
                                        user_id,
                                        ledger_id,
                                        csilk_json_get_string(it, "kind"),
                                        final_key,
                                        final_title,
                                        final_content,
                                        "ai",
                                        0,
                                        1,
                                        "candidate",
                                        0,
                                        csilk_json_get_string(it, "expires_at"),
                                        session_id,
                                        &new_id) == 0 &&
            new_id > 0) {
            cand_cnt++;
        }
    }
    if (cur_active) {
        csilk_json_free(cur_active);
    }
    if (cur_cands) {
        csilk_json_free(cur_cands);
    }
}
