#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"
#include "cli/tui/coding_tui_mermaid_flow_internal.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

void
tm_flow_parse_dir(const char* p, tm_flow_dir_t* dir)
{
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "BT", 2) == 0) {
        *dir = TM_FLOW_BT;
    } else if (strncmp(p, "LR", 2) == 0) {
        *dir = TM_FLOW_LR;
    } else if (strncmp(p, "RL", 2) == 0) {
        *dir = TM_FLOW_RL;
    } else if (strncmp(p, "TD", 2) == 0 || strncmp(p, "TB", 2) == 0) {
        *dir = TM_FLOW_TB;
    }
}

static int
flow_find_group(tm_flow_graph_t* g, const char* id)
{
    for (int i = 0; i < g->group_count; i++) {
        if (strcmp(g->groups[i].id, id) == 0) {
            return i;
        }
    }
    return -1;
}

int
tm_flow_add_group(tm_flow_graph_t* g, const char* id, const char* title)
{
    int idx = flow_find_group(g, id);
    if (idx >= 0) {
        if (title && title[0] && strcmp(g->groups[idx].title, id) == 0) {
            snprintf(g->groups[idx].title, sizeof(g->groups[idx].title), "%s", title);
        }
        return idx;
    }
    if (g->group_count >= (int)TM_MAX_GROUPS) {
        g->overflow = true;
        return -1;
    }
    idx = g->group_count++;
    memset(&g->groups[idx], 0, sizeof(g->groups[idx]));
    snprintf(g->groups[idx].id, sizeof(g->groups[idx].id), "%s", id);
    snprintf(g->groups[idx].title, sizeof(g->groups[idx].title), "%s",
             (title && title[0]) ? title : id);
    return idx;
}

static void
flow_group_add_member(tm_flow_group_t* grp, int node_idx)
{
    for (int i = 0; i < grp->member_count; i++) {
        if (grp->members[i] == node_idx) {
            return;
        }
    }
    if (grp->member_count < (int)TM_MAX_NODES) {
        grp->members[grp->member_count++] = node_idx;
    }
}

int
tm_flow_add_node(tm_flow_graph_t* g, const char* id, const char* label, char shape,
              bool custom, const int* stack, int depth)
{
    int idx = -1;
    for (int i = 0; i < g->node_count; i++) {
        if (strcmp(g->nodes[i].id, id) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        if (g->node_count >= (int)TM_MAX_NODES) {
            g->overflow = true;
            return -1;
        }
        idx = g->node_count++;
        memset(&g->nodes[idx], 0, sizeof(g->nodes[idx]));
        snprintf(g->nodes[idx].id, sizeof(g->nodes[idx].id), "%s", id);
        snprintf(g->nodes[idx].label, sizeof(g->nodes[idx].label), "%s", id);
        g->nodes[idx].shape = 'r';
        g->nodes[idx].group = -1;
        g->nodes[idx].h = 3;
    }
    tm_flow_node_t* n = &g->nodes[idx];
    if (custom) {
        n->has_custom_label = true;
        n->shape = shape ? shape : 'r';
        if (label && label[0]) {
            snprintf(n->label, sizeof(n->label), "%s", label);
        }
    }
    if (depth > 0) {
        if (n->group < 0) {
            n->group = stack[depth - 1];
        }
        for (int i = 0; i < depth; i++) {
            if (stack[i] >= 0 && stack[i] < g->group_count) {
                flow_group_add_member(&g->groups[stack[i]], idx);
            }
        }
    }
    return idx;
}

void
tm_flow_clean_label(const char* src, size_t len, char* dst, size_t cap)
{
    while (len > 0 && (*src == ' ' || *src == '\t')) {
        src++;
        len--;
    }
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\t')) {
        len--;
    }
    if (len >= 2 && src[0] == '"' && src[len - 1] == '"') {
        src++;
        len -= 2;
    }
    tm_clean_inline(src, len, dst, cap);
}

static bool
is_id_char(char ch, char next)
{
    unsigned char u = (unsigned char)ch;
    if (isalnum(u) || ch == '_' || ch == '.' || u >= 0x80) {
        return true;
    }
    if (ch == '-' && (isalnum((unsigned char)next) || next == '_')) {
        return true;
    }
    return false;
}

bool
tm_flow_parse_node(const char** pp, char* id, size_t id_cap, char* label, size_t label_cap,
                char* shape, bool* custom)
{
    const char* p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    size_t il = 0;
    while (*p && is_id_char(*p, p[1]) && il + 1 < id_cap) {
        id[il++] = *p++;
    }
    id[il] = '\0';
    if (il == 0) {
        return false;
    }
    *custom = false;
    *shape = 'r';
    while (*p == ' ' || *p == '\t') p++;
    const char* open = NULL;
    const char* close = NULL;
    int         olen = 0;
    int         clen = 0;
    if (strncmp(p, "(((", 3) == 0) {
        open = "((("; close = ")))"; olen = 3; clen = 3; *shape = 'c';
    } else if (strncmp(p, "((", 2) == 0) {
        open = "(("; close = "))"; olen = 2; clen = 2; *shape = 'o';
    } else if (strncmp(p, "([", 2) == 0) {
        open = "(["; close = "])"; olen = 2; clen = 2; *shape = 's';
    } else if (strncmp(p, "[[", 2) == 0) {
        open = "[["; close = "]]"; olen = 2; clen = 2; *shape = 'q';
    } else if (strncmp(p, "[(", 2) == 0) {
        open = "[("; close = ")]"; olen = 2; clen = 2; *shape = 'y';
    } else if (strncmp(p, "{{", 2) == 0) {
        open = "{{"; close = "}}"; olen = 2; clen = 2; *shape = 'h';
    } else if (*p == '[') {
        open = "["; close = "]"; olen = 1; clen = 1; *shape = 'r';
    } else if (*p == '(') {
        open = "("; close = ")"; olen = 1; clen = 1; *shape = 'b';
    } else if (*p == '{') {
        open = "{"; close = "}"; olen = 1; clen = 1; *shape = 'd';
    } else if (*p == '>') {
        open = ">"; close = "]"; olen = 1; clen = 1; *shape = 'a';
    }
    if (open && close) {
        p += olen;
        const char* end = strstr(p, close);
        const char* body_end = end ? end : p + strlen(p);
        tm_flow_clean_label(p, (size_t)(body_end - p), label, label_cap);
        if (label[0] == '\0') {
            snprintf(label, label_cap, "%s", id);
        }
        *custom = true;
        p = end ? end + clen : body_end;
    } else {
        snprintf(label, label_cap, "%s", id);
    }
    if (strncmp(p, ":::", 3) == 0) {
        while (*p && *p != ' ' && *p != '\t' && *p != ';' && *p != '\n') p++;
    }
    *pp = p;
    return true;
}

bool
tm_flow_parse_edge(const char** pp, char* label, size_t label_cap, bool* dotted,
                bool* thick, bool* invisible)
{
    const char* p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    label[0] = '\0';
    *dotted = false;
    *thick = false;
    *invisible = false;
    if (*p == '<' && (p[1] == '-' || p[1] == '=')) {
        p++;
    }
    if ((*p == 'o' || *p == 'x') && (strncmp(p + 1, "--", 2) == 0 ||
                                     strncmp(p + 1, "-.", 2) == 0 ||
                                     strncmp(p + 1, "==", 2) == 0)) {
        p++;
    }
    bool matched = false;
    if (strncmp(p, "~~~", 3) == 0) {
        p += 3;
        *invisible = true;
        matched = true;
    } else if (strncmp(p, "-->", 3) == 0) {
        p += 3;
        matched = true;
    } else if (strncmp(p, "---", 3) == 0) {
        p += 3;
        matched = true;
    } else if (strncmp(p, "--", 2) == 0) {
        const char* q = p + 2;
        const char* e = strstr(q, "-->");
        const char* e2 = strstr(q, "---");
        if (e2 && (!e || e2 < e)) {
            e = e2;
        }
        if (!e) {
            return false;
        }
        tm_flow_clean_label(q, (size_t)(e - q), label, label_cap);
        p = e + 3;
        matched = true;
    } else if (strncmp(p, "-.->", 4) == 0) {
        p += 4;
        *dotted = true;
        matched = true;
    } else if (strncmp(p, "-.-", 3) == 0) {
        p += 3;
        *dotted = true;
        matched = true;
    } else if (strncmp(p, "-.", 2) == 0) {
        const char* q = p + 2;
        const char* e = strstr(q, ".->");
        if (!e) {
            return false;
        }
        tm_flow_clean_label(q, (size_t)(e - q), label, label_cap);
        p = e + 3;
        *dotted = true;
        matched = true;
    } else if (strncmp(p, "==>", 3) == 0) {
        p += 3;
        *thick = true;
        matched = true;
    } else if (strncmp(p, "===", 3) == 0) {
        p += 3;
        *thick = true;
        matched = true;
    } else if (strncmp(p, "==", 2) == 0) {
        const char* q = p + 2;
        const char* e = strstr(q, "==>");
        if (!e) {
            return false;
        }
        tm_flow_clean_label(q, (size_t)(e - q), label, label_cap);
        p = e + 3;
        *thick = true;
        matched = true;
    }
    if (!matched) {
        return false;
    }
    if (p[0] == 'o' || p[0] == 'x') {
        if (strncmp(p, "o--", 3) == 0 || strncmp(p, "x--", 3) == 0) {
            p += 3;
        }
    }
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '|') {
        p++;
        const char* end = strchr(p, '|');
        const char* body_end = end ? end : p + strlen(p);
        if (label[0] == '\0') {
            tm_flow_clean_label(p, (size_t)(body_end - p), label, label_cap);
        }
        p = end ? end + 1 : body_end;
    }
    *pp = p;
    return true;
}

void
tm_flow_add_edge(tm_flow_graph_t* g, int from, int to, const char* label, bool dotted,
              bool thick, bool invisible)
{
    if (from < 0 || to < 0) {
        return;
    }
    if (g->edge_count >= (int)TM_MAX_EDGES) {
        g->overflow = true;
        return;
    }
    tm_flow_edge_t* e = &g->edges[g->edge_count++];
    memset(e, 0, sizeof(*e));
    e->from = from;
    e->to = to;
    snprintf(e->label, sizeof(e->label), "%s", label ? label : "");
    e->dotted = dotted;
    e->thick = thick;
    e->invisible = invisible;
}
