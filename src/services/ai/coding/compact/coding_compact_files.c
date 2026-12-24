#include "services/ai/coding/compact/coding_compact_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* -------------------------------------------------------------------------- */
/* Compact boundary metadata & session history export                         */
/* -------------------------------------------------------------------------- */

csilk_json_t*
coding_compact_build_meta_json(const char* trigger_name,
                               const char* strategy_name,
                               size_t      compacted_cnt,
                               size_t      tok_before,
                               size_t      tok_after,
                               const char* focus)
{
    csilk_json_t* meta = csilk_json_object();
    csilk_json_add_int(meta, "version", 1);
    csilk_json_add_string(
        meta, "trigger", (trigger_name && trigger_name[0]) ? trigger_name : "manual");
    csilk_json_add_string(
        meta, "strategy", (strategy_name && strategy_name[0]) ? strategy_name : "heuristic");
    csilk_json_add_number(meta, "compacted_messages", (double)compacted_cnt);
    csilk_json_add_number(meta, "tokens_before", (double)tok_before);
    csilk_json_add_number(meta, "tokens_after", (double)tok_after);
    csilk_json_add_number(meta, "timestamp", (double)time(NULL));
    if (focus && focus[0]) {
        csilk_json_add_string(meta, "focus", focus);
    }
    return meta;
}

csilk_json_t*
coding_compact_export_history_from_ai_messages(const csilk_ai_message_t* msgs,
                                               size_t                    mc,
                                               const char*               trigger_name,
                                               const char*               strategy_name,
                                               size_t                    messages_compacted,
                                               size_t                    tokens_before,
                                               size_t                    tokens_after,
                                               const char*               focus)
{
    if (!msgs || mc == 0) {
        return NULL;
    }
    size_t sum_idx = mc;
    for (size_t i = mc; i > 0; i--) {
        if (coding_compact_is_summary_text(msgs[i - 1].content)) {
            sum_idx = i - 1;
            break;
        }
    }
    if (sum_idx >= mc) {
        return NULL;
    }

    csilk_json_t* out = csilk_json_array();
    if (!out) {
        return NULL;
    }
    csilk_json_t* sum_msg = csilk_json_object();
    csilk_json_add_string(sum_msg, "role", "user");
    csilk_json_add_string(sum_msg, "content", msgs[sum_idx].content ? msgs[sum_idx].content : "");
    csilk_json_add_object(
        sum_msg,
        "pico_compact",
        coding_compact_build_meta_json(
            trigger_name, strategy_name, messages_compacted, tokens_before, tokens_after, focus));
    csilk_json_array_append(out, sum_msg);

    const char* last_role = "user";
    bool        skip_next_ckpt_asst = false;
    for (size_t i = sum_idx + 1; i < mc; i++) {
        const csilk_ai_message_t* m = &msgs[i];
        if (!m->role || !m->content || !m->content[0]) {
            continue;
        }
        if (strcmp(m->role, "user") != 0 && strcmp(m->role, "assistant") != 0) {
            continue;
        }
        if (strcmp(m->role, "user") == 0 &&
            strncmp(m->content, "[System checkpoint]", 19) == 0) {
            skip_next_ckpt_asst = true;
            continue;
        }
        if (skip_next_ckpt_asst && strcmp(m->role, "assistant") == 0 && m->tool_call_count == 0) {
            skip_next_ckpt_asst = false;
            continue;
        }
        skip_next_ckpt_asst = false;
        if (strcmp(m->role, "user") == 0 &&
            strncmp(m->content, "[System continuation]", 21) == 0) {
            continue;
        }
        if (strcmp(m->role, "assistant") == 0 && m->tool_call_count > 0) {
            continue;
        }
        if (coding_compact_is_bridge_text(m->content)) {
            continue;
        }
        if (strcmp(m->role, "user") == 0 && strncmp(m->content, "[Runtime notice]", 16) == 0) {
            continue;
        }
        if (strcmp(m->role, "user") == 0 && strcmp(last_role, "user") == 0) {
            csilk_json_t* bridge = csilk_json_object();
            csilk_json_add_string(bridge, "role", "assistant");
            csilk_json_add_string(
                bridge,
                "content",
                "Acknowledged. I have the compacted context and will continue from here.");
            csilk_json_array_append(out, bridge);
            last_role = "assistant";
        }
        if (strcmp(m->role, "assistant") == 0 && strcmp(last_role, "assistant") == 0) {
            size_t        sz = csilk_json_array_size(out);
            csilk_json_t* prev = csilk_json_array_get(out, sz - 1);
            const char*   prev_c = prev ? csilk_json_get_string(prev, "content") : NULL;
            if (prev_c && prev_c[0]) {
                size_t need = strlen(prev_c) + strlen(m->content) + 4;
                char*  merged = (char*)malloc(need);
                if (merged) {
                    snprintf(merged, need, "%s\n\n%s", prev_c, m->content);
                    csilk_json_t* rep = csilk_json_object();
                    csilk_json_add_string(rep, "role", "assistant");
                    csilk_json_add_string(rep, "content", merged);
                    free(merged);
                    csilk_json_t* next = csilk_json_array();
                    for (size_t k = 0; k + 1 < sz; k++) {
                        csilk_json_array_append(next, csilk_json_copy(csilk_json_array_get(out, k)));
                    }
                    csilk_json_array_append(next, rep);
                    csilk_json_free(out);
                    out = next;
                }
            }
            continue;
        }
        csilk_json_t* item = csilk_json_object();
        csilk_json_add_string(item, "role", m->role);
        csilk_json_add_string(item, "content", m->content);
        csilk_json_array_append(out, item);
        last_role = (strcmp(m->role, "user") == 0) ? "user" : "assistant";
    }
    return out;
}

/* -------------------------------------------------------------------------- */
/* Two-pass modified-first touched files extraction                           */
/* -------------------------------------------------------------------------- */

static void
touched_files_add(coding_compact_touched_files_t* tf, const char* path, bool is_modified)
{
    if (!tf || !path || !path[0]) {
        return;
    }
    while (*path == ' ' || *path == '\t' || *path == '\n' || *path == '\r') {
        path++;
    }
    if (!path[0] || strcmp(path, "/dev/null") == 0) {
        return;
    }
    size_t len = strlen(path);
    while (len > 0 && (path[len - 1] == ' ' || path[len - 1] == '\t' || path[len - 1] == ',' ||
                       path[len - 1] == '\n' || path[len - 1] == '\r')) {
        len--;
    }
    if (len == 0 || len >= 256) {
        return;
    }
    char clean[256];
    memcpy(clean, path, len);
    clean[len] = '\0';
    for (size_t i = 0; i < tf->count; i++) {
        if (strcmp(tf->paths[i], clean) == 0) {
            if (is_modified) {
                tf->modified[i] = true;
            }
            return;
        }
    }
    if (tf->count >= CODING_COMPACT_MAX_TOUCHED_FILES) {
        return;
    }
    snprintf(tf->paths[tf->count], 256, "%s", clean);
    tf->modified[tf->count] = is_modified;
    tf->count++;
}

static void
touched_files_add_list(coding_compact_touched_files_t* tf, const char* csv_or_lines, bool is_modified)
{
    if (!tf || !csv_or_lines || !csv_or_lines[0]) {
        return;
    }
    const char* p = csv_or_lines;
    while (*p) {
        while (*p == ',' || *p == '\n' || *p == '\r' || *p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char* start = p;
        while (*p && *p != ',' && *p != '\n' && *p != '\r') {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len > 0 && len < 256) {
            char tmp[256];
            memcpy(tmp, start, len);
            tmp[len] = '\0';
            touched_files_add(tf, tmp, is_modified);
        }
    }
}

static void
extract_patch_paths(coding_compact_touched_files_t* tf, const char* patch)
{
    if (!patch || !patch[0]) {
        return;
    }
    const char* cur = patch;
    while ((cur = strstr(cur, "*** ")) != NULL) {
        const char* fp = NULL;
        if (strncmp(cur, "*** Update File: ", 17) == 0) {
            fp = cur + 17;
        } else if (strncmp(cur, "*** Add File: ", 14) == 0) {
            fp = cur + 14;
        } else if (strncmp(cur, "*** Delete File: ", 17) == 0) {
            fp = cur + 17;
        } else if (strncmp(cur, "*** Move to: ", 13) == 0) {
            fp = cur + 13;
        }
        if (fp) {
            const char* nl = strpbrk(fp, "\r\n");
            size_t      flen = nl ? (size_t)(nl - fp) : strlen(fp);
            if (flen > 0 && flen < 256) {
                char tmp[256];
                memcpy(tmp, fp, flen);
                tmp[flen] = '\0';
                touched_files_add(tf, tmp, true);
            }
        }
        cur += 4;
    }

    const char* line = patch;
    while (*line) {
        if (strncmp(line, "+++ ", 4) == 0) {
            const char* fp = line + 4;
            if (strncmp(fp, "b/", 2) == 0) {
                fp += 2;
            }
            const char* end = fp;
            while (*end && *end != '\r' && *end != '\n' && *end != '\t') {
                end++;
            }
            size_t flen = (size_t)(end - fp);
            if (flen > 0 && flen < 256) {
                char tmp[256];
                memcpy(tmp, fp, flen);
                tmp[flen] = '\0';
                touched_files_add(tf, tmp, true);
            }
        }
        const char* nl = strchr(line, '\n');
        if (!nl) {
            break;
        }
        line = nl + 1;
    }
}

static void
extract_files_from_tool_call(coding_compact_touched_files_t* tf,
                             const char*                     name,
                             const char*                     args_json,
                             bool                            modified_only)
{
    if (!tf || !name || !args_json || !args_json[0]) {
        return;
    }
    bool is_patch = (strcmp(name, "apply_patch") == 0);
    bool is_mod_tool = is_patch || (strcmp(name, "write_file") == 0) ||
                       (strcmp(name, "edit_file") == 0);
    bool is_read_tool = (strcmp(name, "read_file") == 0) ||
                        (strcmp(name, "file_outline") == 0) ||
                        (strcmp(name, "lsp_query") == 0) ||
                        (strcmp(name, "search_files") == 0) ||
                        (strcmp(name, "view_image") == 0);
    if (modified_only && !is_mod_tool) {
        return;
    }
    if (!modified_only && !is_read_tool) {
        return;
    }

    csilk_json_t* obj = csilk_json_parse(args_json);
    if (obj && csilk_json_is_object(obj)) {
        const char* p = csilk_json_get_string(obj, "path");
        if (!p) {
            p = csilk_json_get_string(obj, "file_path");
        }
        if (p && p[0]) {
            touched_files_add(tf, p, is_mod_tool);
        }
        const csilk_json_t* paths_arr = csilk_json_get_array(obj, "paths");
        if (paths_arr && csilk_json_is_array(paths_arr)) {
            size_t pn = csilk_json_array_size(paths_arr);
            for (size_t k = 0; k < pn; k++) {
                const csilk_json_t* item = csilk_json_array_get(paths_arr, k);
                const char*         s = item ? csilk_json_string_value(item) : NULL;
                if (s && s[0]) {
                    touched_files_add(tf, s, is_mod_tool);
                }
            }
        }
        if (is_patch) {
            extract_patch_paths(tf, csilk_json_get_string(obj, "patch"));
        }
    }
    csilk_json_free(obj);
}

static void
collect_json_pass(coding_compact_touched_files_t* tf,
                  const csilk_json_t*             old,
                  size_t                          start,
                  size_t                          end,
                  bool                            modified_only)
{
    for (size_t idx = end; idx > start; idx--) {
        const csilk_json_t* m = csilk_json_array_get(old, idx - 1);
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
            const char*         name = csilk_json_get_string(tc, "name");
            const char*         args = csilk_json_get_string(tc, "arguments");
            const csilk_json_t* fn = csilk_json_get_object(tc, "function");
            if (fn) {
                if (!name) {
                    name = csilk_json_get_string(fn, "name");
                }
                if (!args) {
                    args = csilk_json_get_string(fn, "arguments");
                }
            }
            extract_files_from_tool_call(tf, name, args, modified_only);
        }
    }
}

void
coding_compact_collect_touched_files_json(coding_compact_touched_files_t* tf,
                                          const csilk_json_t*             old,
                                          size_t                          start,
                                          size_t                          end,
                                          const char*                     extra_summary)
{
    memset(tf, 0, sizeof(*tf));
    touched_files_add_list(tf, extra_summary, true);
    collect_json_pass(tf, old, start, end, true);
    collect_json_pass(tf, old, start, end, false);
}

static void
collect_ai_pass(coding_compact_touched_files_t* tf,
                const csilk_ai_message_t*       msgs,
                size_t                          start,
                size_t                          end,
                bool                            modified_only)
{
    for (size_t idx = end; idx > start; idx--) {
        const csilk_ai_message_t* m = &msgs[idx - 1];
        if (!m->tool_calls) {
            continue;
        }
        for (size_t j = 0; j < m->tool_call_count; j++) {
            extract_files_from_tool_call(
                tf, m->tool_calls[j].name, m->tool_calls[j].arguments, modified_only);
        }
    }
}

void
coding_compact_collect_touched_files_ai(coding_compact_touched_files_t* tf,
                                        const csilk_ai_message_t*       msgs,
                                        size_t                          start,
                                        size_t                          end,
                                        const char*                     extra_summary)
{
    memset(tf, 0, sizeof(*tf));
    touched_files_add_list(tf, extra_summary, true);
    collect_ai_pass(tf, msgs, start, end, true);
    collect_ai_pass(tf, msgs, start, end, false);
}
