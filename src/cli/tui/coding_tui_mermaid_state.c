#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static char*
state_trim(char* s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    size_t l = strlen(s);
    while (l > 0 && isspace((unsigned char)s[l - 1])) s[--l] = '\0';
    return s;
}

static void
state_emit_edge(sbuf_t* b, const char* left, const char* right, const char* label,
                bool* start_decl, bool* end_decl)
{
    const char* l = left;
    const char* r = right;
    if (strcmp(left, "[*]") == 0) {
        l = "__start";
        if (!*start_decl) {
            sb_append(b, "__start((●))\n");
            *start_decl = true;
        }
    }
    if (strcmp(right, "[*]") == 0) {
        r = "__end";
        if (!*end_decl) {
            sb_append(b, "__end((◉))\n");
            *end_decl = true;
        }
    }
    if (!*l || !*r) return;
    sb_append(b, l);
    if (label && *label) {
        char clean[128];
        tm_clean_inline(label, strlen(label), clean, sizeof(clean));
        for (char* q = clean; *q; q++) {
            if (*q == '|') *q = '/';
        }
        if (clean[0]) {
            sb_append(b, " -->|");
            sb_append(b, clean);
            sb_append(b, "| ");
        } else {
            sb_append(b, " --> ");
        }
    } else {
        sb_append(b, " --> ");
    }
    sb_append(b, r);
    sb_append(b, "\n");
}

bool
tm_render_state(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                tui_mermaid_result_t* out)
{
    if (!src || len == 0) return false;
    char dir[8] = "TD";
    sbuf_t b = {0};
    bool start_decl = false, end_decl = false;
    bool saw_any = false;
    bool in_note = false;
    size_t pos = 0;
    while (pos < len) {
        size_t end = pos;
        while (end < len && src[end] != '\n') end++;
        size_t ll = end - pos;
        char line[512];
        if (ll >= sizeof(line)) ll = sizeof(line) - 1;
        memcpy(line, src + pos, ll);
        line[ll] = '\0';
        pos = end < len ? end + 1 : len;
        char* s = state_trim(line);
        if (!*s || strncmp(s, "%%", 2) == 0) continue;
        if (in_note) {
            if (strcmp(s, "end note") == 0) in_note = false;
            continue;
        }
        if (strncmp(s, "stateDiagram", 12) == 0) continue;
        if (strncmp(s, "note ", 5) == 0) {
            if (!strstr(s, ":")) in_note = true;
            continue;
        }
        if (strncmp(s, "direction ", 10) == 0) {
            char* d = state_trim(s + 10);
            if (strcmp(d, "LR") == 0 || strcmp(d, "RL") == 0 ||
                strcmp(d, "TB") == 0 || strcmp(d, "BT") == 0) {
                snprintf(dir, sizeof(dir), "%s", d);
            }
            continue;
        }
        if (strncmp(s, "classDef", 8) == 0 || strncmp(s, "class ", 6) == 0 ||
            strncmp(s, "style ", 6) == 0 || strncmp(s, "click ", 6) == 0 ||
            strncmp(s, "accTitle", 8) == 0 || strncmp(s, "accDescr", 8) == 0) {
            continue;
        }
        if (strncmp(s, "state ", 6) == 0) {
            char* p = state_trim(s + 6);
            if (!*p || strchr(p, '{')) continue;
            if (p[0] == '"') {
                char* q = strchr(p + 1, '"');
                if (!q) continue;
                *q = '\0';
                char* as = strstr(q + 1, " as ");
                if (!as) continue;
                char* id = state_trim(as + 4);
                if (!*id) continue;
                char label[96];
                tm_clean_inline(p + 1, strlen(p + 1), label, sizeof(label));
                sb_append(&b, id);
                sb_append(&b, "[");
                sb_append(&b, label[0] ? label : id);
                sb_append(&b, "]\n");
                saw_any = true;
                continue;
            }
            if (strchr(p, ':')) continue;
            char* id = p;
            char* sp = id;
            while (*sp && !isspace((unsigned char)*sp)) sp++;
            *sp = '\0';
            sb_append(&b, id);
            sb_append(&b, "[");
            sb_append(&b, id);
            sb_append(&b, "]\n");
            saw_any = true;
            continue;
        }
        if (strcmp(s, "}") == 0) continue;
        char* arrow = strstr(s, "-->");
        if (!arrow) continue;
        *arrow = '\0';
        char* left = state_trim(s);
        char* right = arrow + 3;
        char* colon = strchr(right, ':');
        char* label = NULL;
        if (colon) {
            *colon = '\0';
            label = state_trim(colon + 1);
        }
        right = state_trim(right);
        if (!*left || !*right) continue;
        /* Keep left/right state ids simple for the flow parser. */
        char lid[48], rid[48];
        tm_clean_inline(left, strlen(left), lid, sizeof(lid));
        tm_clean_inline(right, strlen(right), rid, sizeof(rid));
        if (!lid[0] || !rid[0]) continue;
        state_emit_edge(&b, lid, rid, label, &start_decl, &end_decl);
        saw_any = true;
        if (b.len > 65536) break;
    }
    if (!saw_any || b.len == 0) {
        sb_free(&b);
        return false;
    }
    sbuf_t flow = {0};
    sb_printf(&flow, "flowchart %s\n", dir);
    sb_append_n(&flow, b.data ? b.data : "", b.len);
    sb_free(&b);
    bool ok = tm_render_flow(flow.data ? flow.data : "", flow.len, max_cols, th, out);
    sb_free(&flow);
    return ok;
}
