#include "services/ai/policy/path_gate_bash_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char*
tok_base(const char* tok)
{
    const char* slash = strrchr(tok, '/');
    return slash ? slash + 1 : tok;
}

void
pg_toklist_free(pg_toklist_t* l)
{
    if (!l) {
        return;
    }
    for (int i = 0; i < l->count; i++) {
        free(l->items[i]);
    }
    free(l->items);
    l->items = NULL;
    l->count = 0;
    l->cap = 0;
}

static void
tl_push(pg_toklist_t* l, const char* s, size_t n)
{
    while (n > 0 && isspace((unsigned char)*s)) {
        s++;
        n--;
    }
    while (n > 0 && isspace((unsigned char)s[n - 1])) {
        n--;
    }
    if (n == 0) {
        return;
    }
    if (l->count == l->cap) {
        int    ncap = l->cap ? l->cap * 2 : 16;
        char** ni = (char**)realloc(l->items, (size_t)ncap * sizeof(char*));
        if (!ni) {
            return;
        }
        l->items = ni;
        l->cap = ncap;
    }
    char* tok = (char*)malloc(n + 1);
    if (!tok) {
        return;
    }
    memcpy(tok, s, n);
    tok[n] = '\0';
    l->items[l->count++] = tok;
}

void
pg_tokenize_segment(const char* seg, pg_toklist_t* toks)
{
    const char* p = seg;
    char        buf[4096];
    size_t      bi = 0;
    while (*p) {
        char c = *p;
        if (c == '\'' || c == '"') {
            char q = c;
            if (bi + 1 < sizeof(buf)) {
                buf[bi++] = *p;
            }
            p++;
            while (*p) {
                if (bi + 1 < sizeof(buf)) {
                    buf[bi++] = *p;
                }
                if (*p == q) {
                    p++;
                    break;
                }
                p++;
            }
            continue;
        }
        if (isspace((unsigned char)c)) {
            if (bi > 0) {
                tl_push(toks, buf, bi);
                bi = 0;
            }
            p++;
            continue;
        }
        if (c == '>' || c == '<') {
            if (bi > 0) {
                bool alldig = true;
                for (size_t i = 0; i < bi; i++) {
                    if (!isdigit((unsigned char)buf[i])) {
                        alldig = false;
                        break;
                    }
                }
                if (alldig) {
                    bi = 0;
                } else {
                    tl_push(toks, buf, bi);
                    bi = 0;
                }
            }
            if (c == '>' && p[1] == '>') {
                tl_push(toks, ">>", 2);
                p += 2;
            } else {
                tl_push(toks, c == '>' ? ">" : "<", 1);
                p++;
            }
            continue;
        }
        if (bi + 1 < sizeof(buf)) {
            buf[bi++] = c;
        }
        p++;
    }
    if (bi > 0) {
        tl_push(toks, buf, bi);
    }
}

int
pg_split_segments(const char* cmd, char*** out_segs, int* out_count)
{
    *out_segs = NULL;
    *out_count = 0;
    if (!cmd) {
        return 0;
    }
    size_t  cap = strlen(cmd) + 1;
    char*   joined = (char*)malloc(cap);
    if (!joined) {
        return 0;
    }
    size_t ji = 0;
    for (size_t i = 0; cmd[i];) {
        if (cmd[i] == '\\' && cmd[i + 1] == '\n') {
            i += 2;
        } else if (cmd[i] == '\\' && cmd[i + 1] == '\r' && cmd[i + 2] == '\n') {
            i += 3;
        } else {
            joined[ji++] = cmd[i++];
        }
    }
    joined[ji] = '\0';

    char** segs = NULL;
    int    nseg = 0;
    int    scap = 0;
    const char* p = joined;
    while (*p) {
        char   q = 0;
        size_t start = (size_t)(p - joined);
        while (*p) {
            char c = *p;
            if (q) {
                if (c == '\\' && q == '"' && p[1]) {
                    p += 2;
                    continue;
                }
                if (c == q) {
                    q = 0;
                }
                p++;
                continue;
            }
            if (c == '\'' || c == '"') {
                q = c;
                p++;
                continue;
            }
            if (c == '\\' && p[1]) {
                p += 2;
                continue;
            }
            if (c == ';' || c == '\n') {
                break;
            }
            if ((c == '&' && p[1] == '&') || (c == '|' && p[1] == '|')) {
                break;
            }
            if (c == '|') {
                if (p > joined && p[-1] == '>') {
                    p++;
                    continue;
                }
                break;
            }
            p++;
        }
        size_t slen = (size_t)(p - joined) - start;
        while (slen > 0 && isspace((unsigned char)joined[start])) {
            start++;
            slen--;
        }
        while (slen > 0 && isspace((unsigned char)joined[start + slen - 1])) {
            slen--;
        }
        if (slen > 0) {
            if (nseg == scap) {
                int    nc = scap ? scap * 2 : 8;
                char** ns = (char**)realloc(segs, (size_t)nc * sizeof(char*));
                if (!ns) {
                    break;
                }
                segs = ns;
                scap = nc;
            }
            char* s = (char*)malloc(slen + 1);
            if (!s) {
                break;
            }
            memcpy(s, joined + start, slen);
            s[slen] = '\0';
            segs[nseg++] = s;
        }
        if (!*p) {
            break;
        }
        if (*p == ';' || *p == '\n') {
            p++;
        } else if ((*p == '&' && p[1] == '&') || (*p == '|' && p[1] == '|')) {
            p += 2;
        } else if (*p == '|') {
            p++;
        }
    }
    free(joined);
    *out_segs = segs;
    *out_count = nseg;
    return nseg;
}

int
pg_effective_index(const pg_toklist_t* toks)
{
    int i = 0;
    while (i < toks->count) {
        const char* t = toks->items[i];
        if (t[0] == '-' || strchr(t, '=') != NULL) {
            i++;
            continue;
        }
        const char* b = tok_base(t);
        if (strcmp(b, "sudo") == 0 || strcmp(b, "doas") == 0 || strcmp(b, "env") == 0 ||
            strcmp(b, "timeout") == 0 || strcmp(b, "nice") == 0 || strcmp(b, "ionice") == 0 ||
            strcmp(b, "stdbuf") == 0 || strcmp(b, "time") == 0 || strcmp(b, "command") == 0 ||
            strcmp(b, "builtin") == 0) {
            i++;
            if (strcmp(b, "timeout") == 0 || strcmp(b, "stdbuf") == 0 || strcmp(b, "ionice") == 0) {
                while (i < toks->count &&
                       (toks->items[i][0] == '-' || strchr(toks->items[i], '=') != NULL)) {
                    i++;
                }
                if (i < toks->count) {
                    i++;
                }
            }
            continue;
        }
        return i;
    }
    return -1;
}

void
pg_strip_quotes_copy(const char* in, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!in) {
        return;
    }
    size_t n = strlen(in);
    if (n >= 2 && (in[0] == '"' || in[0] == '\'') && in[n - 1] == in[0]) {
        in++;
        n -= 2;
    }
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, in, n);
    out[n] = '\0';
}

void
pg_command_word(const char* tok, char* out, size_t cap)
{
    char clean[512];
    pg_strip_quotes_copy(tok, clean, sizeof(clean));
    const char* b = tok_base(clean);
    while (*b == '\\') {
        b++;
    }
    snprintf(out, cap, "%s", b);
}

bool
pg_segment_has_redirect(const pg_toklist_t* toks)
{
    for (int i = 0; i < toks->count; i++) {
        if (strcmp(toks->items[i], ">") == 0 || strcmp(toks->items[i], ">>") == 0) {
            return true;
        }
    }
    return false;
}
