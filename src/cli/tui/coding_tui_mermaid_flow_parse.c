#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"
#include "cli/tui/coding_tui_mermaid_flow.h"
#include "cli/tui/coding_tui_mermaid_flow_internal.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>


static void
flow_parse_statement(tm_flow_graph_t* g, const char* stmt, const int* stack, int depth)
{
    const char* p = stmt;
    char        id[TM_FLOW_ID];
    char        label[TM_FLOW_LABEL];
    char        shape = 'r';
    bool        custom = false;
    if (!tm_flow_parse_node(&p, id, sizeof(id), label, sizeof(label), &shape, &custom)) {
        return;
    }
    int prev = tm_flow_add_node(g, id, label, shape, custom, stack, depth);
    char elabel[TM_FLOW_EDGE_LBL] = {0};
    bool dotted = false, thick = false, invisible = false;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '\n' || *p == '\r') {
            break;
        }
        if (*p == '&') {
            p++;
            if (!tm_flow_parse_node(&p, id, sizeof(id), label, sizeof(label), &shape, &custom)) {
                break;
            }
            int cur = tm_flow_add_node(g, id, label, shape, custom, stack, depth);
            tm_flow_add_edge(g, prev, cur, elabel, dotted, thick, invisible);
            prev = cur;
            continue;
        }
        if (!tm_flow_parse_edge(&p, elabel, sizeof(elabel), &dotted, &thick, &invisible)) {
            break;
        }
        while (*p == ' ' || *p == '\t') p++;
        if (!tm_flow_parse_node(&p, id, sizeof(id), label, sizeof(label), &shape, &custom)) {
            break;
        }
        int cur = tm_flow_add_node(g, id, label, shape, custom, stack, depth);
        tm_flow_add_edge(g, prev, cur, elabel, dotted, thick, invisible);
        prev = cur;
    }
}

static bool
starts_word(const char* line, const char* word)
{
    size_t wl = strlen(word);
    if (strncmp(line, word, wl) != 0) {
        return false;
    }
    char c = line[wl];
    return c == '\0' || c == ' ' || c == '\t' || c == '[' || c == ':' || c == '\r';
}

void
tm_flow_parse(const char* src, size_t len, tm_flow_graph_t* g, bool* out_ok)
{
    memset(g, 0, sizeof(*g));
    g->dir = TM_FLOW_TB;
    *out_ok = false;
    int  stack[TM_FLOW_MAX_GROUP_STACK];
    int  depth = 0;
    bool saw_header = false;
    size_t pos = 0;
    while (pos < len) {
        size_t end = pos;
        while (end < len && src[end] != '\n') end++;
        size_t ll = end - pos;
        if (ll >= 1024) ll = 1023;
        char line[1024];
        memcpy(line, src + pos, ll);
        line[ll] = '\0';
        while (ll > 0 && (line[ll - 1] == '\r' || line[ll - 1] == ' ' || line[ll - 1] == '\t')) {
            line[--ll] = '\0';
        }
        char* l = line;
        while (*l == ' ' || *l == '\t') l++;
        pos = end < len ? end + 1 : len;
        if (*l == '\0' || strncmp(l, "%%", 2) == 0) {
            continue;
        }
        char* comment = strstr(l, "%%");
        if (comment) {
            *comment = '\0';
            while (comment > l && (comment[-1] == ' ' || comment[-1] == '\t')) {
                *--comment = '\0';
            }
        }
        if (strncmp(l, "---", 3) == 0 && l[3] == '\0') {
            continue;
        }
        if (!saw_header && (starts_word(l, "flowchart") || starts_word(l, "graph"))) {
            saw_header = true;
            const char* dp = l + (strncmp(l, "flowchart", 9) == 0 ? 9 : 5);
            tm_flow_parse_dir(dp, &g->dir);
            continue;
        }
        if (starts_word(l, "subgraph")) {
            char* p = l + 8;
            while (*p == ' ' || *p == '\t') p++;
            char id[TM_FLOW_ID] = {0};
            char title[TM_FLOW_LABEL] = {0};
            size_t il = 0;
            if (*p == '"') {
                p++;
                char* q = strchr(p, '"');
                size_t ql = q ? (size_t)(q - p) : strlen(p);
                tm_flow_clean_label(p, ql, id, sizeof(id));
                snprintf(title, sizeof(title), "%s", id);
                p = q ? q + 1 : p + ql;
            } else {
                while (*p && *p != ' ' && *p != '\t' && *p != '[' && il + 1 < sizeof(id)) {
                    id[il++] = *p++;
                }
                id[il] = '\0';
                while (*p == ' ' || *p == '\t') p++;
                if (*p == '[') {
                    const char* q = strchr(p + 1, ']');
                    tm_flow_clean_label(p + 1, q ? (size_t)(q - p - 1) : strlen(p + 1),
                                     title, sizeof(title));
                }
            }
            if (!id[0]) {
                snprintf(id, sizeof(id), "group%d", g->group_count);
            }
            if (!title[0]) {
                snprintf(title, sizeof(title), "%s", id);
            }
            int gi = tm_flow_add_group(g, id, title);
            if (depth < TM_FLOW_MAX_GROUP_STACK) {
                stack[depth++] = gi;
            } else {
                g->overflow = true;
            }
            continue;
        }
        if (strcmp(l, "end") == 0) {
            if (depth > 0) {
                depth--;
            }
            continue;
        }
        if (starts_word(l, "direction")) {
            tm_flow_parse_dir(l + 9, &g->dir);
            continue;
        }
        if (starts_word(l, "classDef") || starts_word(l, "class") ||
            starts_word(l, "style") || starts_word(l, "linkStyle") ||
            starts_word(l, "click") || starts_word(l, "accTitle") ||
            starts_word(l, "accDescr")) {
            continue;
        }
        if (starts_word(l, "flowchart") || starts_word(l, "graph")) {
            const char* dp = l + (strncmp(l, "flowchart", 9) == 0 ? 9 : 5);
            tm_flow_parse_dir(dp, &g->dir);
            continue;
        }
        const char* seg = l;
        char        buf[1024];
        size_t      bi = 0;
        int         br = 0;
        bool        quote = false;
        for (const char* q = l; ; q++) {
            char ch = *q;
            if (ch == '"' && (q == l || q[-1] != '\\')) {
                quote = !quote;
            } else if (!quote && (ch == '[' || ch == '(' || ch == '{')) {
                br++;
            } else if (!quote && (ch == ']' || ch == ')' || ch == '}')) {
                if (br > 0) br--;
            }
            if (ch == '\0' || (ch == ';' && !quote && br == 0)) {
                buf[bi] = '\0';
                flow_parse_statement(g, seg, stack, depth);
                if (ch == '\0') {
                    break;
                }
                seg = q + 1;
                bi = 0;
                continue;
            }
            if (bi + 1 < sizeof(buf)) {
                buf[bi++] = ch;
            }
        }
    }
    *out_ok = saw_header && g->node_count > 0 && !g->overflow;
}
