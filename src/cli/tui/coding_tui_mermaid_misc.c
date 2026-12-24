#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ── Mindmap ──────────────────────────────────────────────────────────── */

typedef struct {
    char label[144];
    int  indent;
    int  parent;
} mind_node_t;

static void
mind_extract_label(const char* raw, char* dst, size_t cap)
{
    char clean[192];
    tm_clean_inline(raw, strlen(raw), clean, sizeof(clean));
    char* s = clean;
    char* start = NULL;
    char  close = 0;
    char* p = s;
    while (*p && !start) {
        if (*p == '[') {
            start = p + 1;
            close = ']';
            break;
        }
        if (*p == '(') {
            start = p + 1;
            if (*start == '(') start++;
            if (*start == '(') start++;
            close = ')';
            break;
        }
        if (*p == '{') {
            start = p + 1;
            close = '}';
            break;
        }
        if (*p == ')' && p[1] == '[') {
            start = p + 2;
            close = ']';
            break;
        }
        if (*p == '>' && p > s && p[-1] == ']') {
            p++;
            continue;
        }
        p++;
    }
    const char* out = s;
    size_t      out_len = strlen(s);
    if (start) {
        char* end = strrchr(start, close);
        if (!end || end <= start) {
            end = start + strlen(start);
            while (end > start && end[-1] == close) end--;
        }
        out = start;
        out_len = (size_t)(end - start);
    }
    if (out_len >= 2 && out[0] == '"' && out[out_len - 1] == '"') {
        out++;
        out_len -= 2;
    }
    while (out_len > 0 && isspace((unsigned char)*out)) {
        out++;
        out_len--;
    }
    while (out_len > 0 && isspace((unsigned char)out[out_len - 1])) {
        out_len--;
    }
    if (out_len >= cap) out_len = cap - 1;
    memcpy(dst, out, out_len);
    dst[out_len] = '\0';
}

static void
mind_append_line(tui_mermaid_result_t* out, const char* prefix, const char* label,
                 const char* color, int max_cols)
{
    char line[384];
    snprintf(line, sizeof(line), "%.255s%.126s", prefix, label);
    tm_push_plain(out, line, color, max_cols);
}

static void
mind_render_node(const mind_node_t* nodes, int count, int idx, const char* prefix,
                 bool is_last, bool is_root, const tui_theme_t* th,
                 tui_mermaid_result_t* out, int max_cols)
{
    char pbuf[256];
    const char* color = is_root ? th->accent_bold : th->text;
    if (is_root) {
        snprintf(pbuf, sizeof(pbuf), "%s", prefix);
        mind_append_line(out, pbuf, nodes[idx].label, color, max_cols);
    } else {
        snprintf(pbuf, sizeof(pbuf), "%s%s", prefix, is_last ? "└─ " : "├─ ");
        mind_append_line(out, pbuf, nodes[idx].label, color, max_cols);
    }
    char child_prefix[256];
    if (is_root) {
        snprintf(child_prefix, sizeof(child_prefix), "%s", prefix);
    } else {
        snprintf(child_prefix, sizeof(child_prefix), "%s%s", prefix, is_last ? "   " : "│  ");
    }
    int child_count = 0;
    for (int j = idx + 1; j < count; j++) {
        if (nodes[j].parent == idx) child_count++;
    }
    int seen = 0;
    for (int j = idx + 1; j < count; j++) {
        if (nodes[j].parent != idx) continue;
        seen++;
        mind_render_node(nodes, count, j, child_prefix, seen == child_count, false, th, out, max_cols);
    }
}

bool
tm_render_mindmap(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                  tui_mermaid_result_t* out)
{
    if (!src || len == 0) return false;
    mind_node_t nodes[TM_MAX_NODES];
    int         count = 0;
    int         stack[TM_MAX_NODES];
    int         stack_count = 0;
    char        title[128] = {0};
    size_t      pos = 0;
    bool        header = false;
    while (pos < len) {
        size_t end = pos;
        while (end < len && src[end] != '\n') end++;
        char   line[512];
        size_t ll = end - pos;
        if (ll >= sizeof(line)) ll = sizeof(line) - 1;
        memcpy(line, src + pos, ll);
        line[ll] = '\0';
        pos = end < len ? end + 1 : end;
        if (line[0] == '\r') line[0] = '\0';
        char* t = line;
        while (*t && isspace((unsigned char)*t)) t++;
        size_t tl = strlen(t);
        while (tl > 0 && isspace((unsigned char)t[tl - 1])) t[--tl] = '\0';
        if (*t == '\0' || strncmp(t, "%%", 2) == 0) continue;
        if (!header) {
            header = true;
            if (strncasecmp(t, "mindmap", 7) == 0) continue;
        }
        if (strncasecmp(t, "title ", 6) == 0) {
            char clean[128];
            tm_clean_inline(t + 6, strlen(t + 6), clean, sizeof(clean));
            snprintf(title, sizeof(title), "%s", clean);
            continue;
        }
        if (strncasecmp(t, "direction ", 10) == 0 || strncasecmp(t, "classDef", 8) == 0 ||
            strncasecmp(t, "class ", 6) == 0 || strncasecmp(t, "style ", 6) == 0) {
            continue;
        }
        if (count >= (int)TM_MAX_NODES) return false;
        int indent = 0;
        for (const char* q = line; *q == ' ' || *q == '\t'; q++) {
            indent += (*q == '\t') ? 2 : 1;
        }
        int parent = -1;
        while (stack_count > 0 && nodes[stack[stack_count - 1]].indent >= indent) {
            stack_count--;
        }
        if (stack_count > 0) parent = stack[stack_count - 1];
        if (parent >= 0 && nodes[parent].indent == indent) {
            while (stack_count > 0 && nodes[stack[stack_count - 1]].indent >= indent) stack_count--;
            parent = stack_count > 0 ? stack[stack_count - 1] : -1;
        }
        nodes[count].indent = indent;
        nodes[count].parent = parent;
        mind_extract_label(t, nodes[count].label, sizeof(nodes[count].label));
        if (nodes[count].label[0] == '\0') continue;
        stack[stack_count++] = count;
        count++;
    }
    if (count == 0) return false;
    if (title[0]) {
        tm_push_plain(out, title, th->accent_bold, max_cols);
    }
    int root = 0;
    while (root < count && nodes[root].parent >= 0) root++;
    if (root >= count) root = 0;
    mind_render_node(nodes, count, root, "", true, true, th, out, max_cols);
    for (int i = 0; i < count; i++) {
        if (nodes[i].parent < 0 && i != root) {
            mind_render_node(nodes, count, i, "", true, true, th, out, max_cols);
        }
    }
    return out->count > 0;
}

/* ── Git graph ────────────────────────────────────────────────────────── */

typedef struct {
    char name[40];
} git_branch_t;

bool
tm_render_gitgraph(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                   tui_mermaid_result_t* out)
{
    if (!src || len == 0) return false;
    git_branch_t branches[8];
    int          branch_count = 0;
    int          current = -1;
    int          commit_seq = 0;
    char         title[128] = {0};
    size_t       pos = 0;
    bool         header = false;
    while (pos < len) {
        size_t end = pos;
        while (end < len && src[end] != '\n') end++;
        char   line[512];
        size_t ll = end - pos;
        if (ll >= sizeof(line)) ll = sizeof(line) - 1;
        memcpy(line, src + pos, ll);
        line[ll] = '\0';
        pos = end < len ? end + 1 : end;
        if (line[0] == '\r') line[0] = '\0';
        char* t = line;
        while (*t && isspace((unsigned char)*t)) t++;
        size_t tl = strlen(t);
        while (tl > 0 && isspace((unsigned char)t[tl - 1])) t[--tl] = '\0';
        if (*t == '\0' || strncmp(t, "%%", 2) == 0) continue;
        if (!header) {
            header = true;
            if (strncasecmp(t, "gitGraph", 8) == 0) continue;
        }
        if (strncasecmp(t, "title ", 6) == 0) {
            char clean[128];
            tm_clean_inline(t + 6, strlen(t + 6), clean, sizeof(clean));
            snprintf(title, sizeof(title), "%s", clean);
            continue;
        }
        if (strncasecmp(t, "%%{", 3) == 0 || strncasecmp(t, "config", 6) == 0) {
            if (strchr(t, '}')) continue;
        }
        if (strncasecmp(t, "branch ", 7) == 0) {
            char name[40];
            tm_clean_inline(t + 7, strlen(t + 7), name, sizeof(name));
            char* sp = strpbrk(name, " \t");
            if (sp) *sp = '\0';
            if (!name[0]) continue;
            if (branch_count >= 8) return false;
            snprintf(branches[branch_count].name, sizeof(branches[branch_count].name), "%s", name);
            current = branch_count++;
            char msg[96];
            snprintf(msg, sizeof(msg), "branch %s", name);
            tm_push_plain(out, msg, th->muted, max_cols);
            continue;
        }
        if (strncasecmp(t, "checkout ", 9) == 0 || strncasecmp(t, "switch ", 7) == 0) {
            const char* arg = t + (strncasecmp(t, "checkout ", 9) == 0 ? 9 : 7);
            char name[40];
            tm_clean_inline(arg, strlen(arg), name, sizeof(name));
            char* sp = strpbrk(name, " \t");
            if (sp) *sp = '\0';
            for (int i = 0; i < branch_count; i++) {
                if (strcmp(branches[i].name, name) == 0) {
                    current = i;
                    break;
                }
            }
            continue;
        }
        if (strncasecmp(t, "merge ", 6) == 0) {
            char arg[64];
            tm_clean_inline(t + 6, strlen(t + 6), arg, sizeof(arg));
            char* sp = strpbrk(arg, " \t");
            char  tag[48] = {0};
            if (sp) {
                char* idp = strstr(sp, "id:");
                if (idp) {
                    tm_clean_inline(idp + 3, strlen(idp + 3), tag, sizeof(tag));
                    char* q = strchr(tag, '"');
                    if (q) {
                        q++;
                        char* e = strchr(q, '"');
                        if (e) *e = '\0';
                        memmove(tag, q, strlen(q) + 1);
                    }
                }
                *sp = '\0';
            }
            char msg[160];
            const char* bname = current >= 0 ? branches[current].name : "main";
            if (tag[0]) {
                snprintf(msg, sizeof(msg), "%s ◆ merge %s [%s]", bname, arg, tag);
            } else {
                snprintf(msg, sizeof(msg), "%s ◆ merge %s", bname, arg);
            }
            tm_push_plain(out, msg, th->accent, max_cols);
            continue;
        }
        if (strncasecmp(t, "commit", 6) == 0 && (t[6] == '\0' || isspace((unsigned char)t[6]))) {
            if (branch_count == 0) {
                snprintf(branches[0].name, sizeof(branches[0].name), "main");
                branch_count = 1;
                current = 0;
            }
            commit_seq++;
            char id[48];
            snprintf(id, sizeof(id), "C%d", commit_seq);
            char tag[48] = {0};
            const char* idp = strstr(t + 6, "id:");
            if (idp) {
                char raw[64];
                tm_clean_inline(idp + 3, strlen(idp + 3), raw, sizeof(raw));
                char* q = strchr(raw, '"');
                if (q) {
                    q++;
                    char* e = strchr(q, '"');
                    if (e) *e = '\0';
                    snprintf(id, sizeof(id), "%.47s", q);
                } else {
                    char* sp = strpbrk(raw, " \t");
                    if (sp) *sp = '\0';
                    if (raw[0]) snprintf(id, sizeof(id), "%.47s", raw);
                }
            }
            const char* tagp = strstr(t + 6, "tag:");
            if (tagp) {
                char raw[64];
                tm_clean_inline(tagp + 4, strlen(tagp + 4), raw, sizeof(raw));
                char* q = strchr(raw, '"');
                if (q) {
                    q++;
                    char* e = strchr(q, '"');
                    if (e) *e = '\0';
                    snprintf(tag, sizeof(tag), "%.47s", q);
                } else {
                    char* sp = strpbrk(raw, " \t");
                    if (sp) *sp = '\0';
                    if (raw[0]) snprintf(tag, sizeof(tag), "%.47s", raw);
                }
            }
            char msg[160];
            const char* bname = current >= 0 ? branches[current].name : "main";
            if (tag[0]) {
                snprintf(msg, sizeof(msg), "%s ● %s [%s]", bname, id, tag);
            } else {
                snprintf(msg, sizeof(msg), "%s ● %s", bname, id);
            }
            tm_push_plain(out, msg, th->text, max_cols);
        }
    }
    if (commit_seq == 0 && branch_count == 0 && out->count == 0) return false;
    if (title[0]) {
        /* Title is emitted last in the prepend-free stream; emit at end is acceptable. */
        char tline[160];
        snprintf(tline, sizeof(tline), "gitGraph: %s", title);
        tm_push_plain(out, tline, th->text_bold, max_cols);
    }
    return out->count > 0;
}
