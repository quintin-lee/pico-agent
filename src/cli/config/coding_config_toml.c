#include "cli/config/coding_config.h"
#include "csilk/csilk.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* Zero-dependency Codex-compatible TOML subset parser                        */
/* -------------------------------------------------------------------------- */

static void
toml_skip_ws(const char** pp)
{
    while (**pp == ' ' || **pp == '\t') {
        (*pp)++;
    }
}

static void
toml_skip_ws_nl_comments(const char** pp)
{
    const char* p = *pp;
    while (*p) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
            continue;
        }
        if (*p == '#') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        break;
    }
    *pp = p;
}

static size_t
toml_encode_utf8(unsigned int cp, char* out, size_t rem)
{
    if (cp <= 0x7F && rem >= 1) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp <= 0x7FF && rem >= 2) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp <= 0xFFFF && rem >= 3) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    if (cp <= 0x10FFFF && rem >= 4) {
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    return 0;
}

static bool
toml_parse_hex_digits(const char** pp, int digits, unsigned int* out)
{
    unsigned int v = 0;
    const char*  p = *pp;
    for (int i = 0; i < digits; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') {
            v |= (unsigned int)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            v |= (unsigned int)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            v |= (unsigned int)(c - 'A' + 10);
        } else {
            return false;
        }
    }
    *pp = p + digits;
    *out = v;
    return true;
}

static bool
toml_parse_string(const char** pp, char* out, size_t cap)
{
    toml_skip_ws(pp);
    const char* p = *pp;
    if (*p != '"' && *p != '\'') {
        return false;
    }
    char q = *p;
    bool is_multi = (p[0] == q && p[1] == q && p[2] == q);
    p += is_multi ? 3 : 1;
    if (is_multi) {
        if (*p == '\r' && p[1] == '\n') {
            p += 2;
        } else if (*p == '\n') {
            p++;
        }
    }
    size_t pos = 0;
    while (*p) {
        if (is_multi) {
            if (p[0] == q && p[1] == q && p[2] == q) {
                p += 3;
                if (out && cap > 0) {
                    out[pos] = '\0';
                }
                *pp = p;
                return true;
            }
        } else if (*p == q) {
            p++;
            if (out && cap > 0) {
                out[pos] = '\0';
            }
            *pp = p;
            return true;
        }
        char ch = *p++;
        if (q == '"' && ch == '\\' && *p) {
            char esc = *p++;
            if (is_multi && (esc == '\n' || (esc == '\r' && *p == '\n'))) {
                if (esc == '\r') {
                    p++;
                }
                while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
                    p++;
                }
                continue;
            }
            if (esc == 'n') {
                ch = '\n';
            } else if (esc == 't') {
                ch = '\t';
            } else if (esc == 'r') {
                ch = '\r';
            } else if (esc == 'b') {
                ch = '\b';
            } else if (esc == 'f') {
                ch = '\f';
            } else if (esc == 'u' || esc == 'U') {
                unsigned int cp = 0;
                int          nd = (esc == 'u') ? 4 : 8;
                if (toml_parse_hex_digits(&p, nd, &cp)) {
                    if (out && pos + 1 < cap) {
                        pos += toml_encode_utf8(cp, out + pos, cap - 1 - pos);
                    }
                    continue;
                }
                ch = esc;
            } else {
                ch = esc;
            }
        }
        if (out && pos + 1 < cap) {
            out[pos++] = ch;
        }
    }
    return false;
}

static bool
toml_parse_key_segment(const char** pp, char* out, size_t cap)
{
    toml_skip_ws(pp);
    if (**pp == '"' || **pp == '\'') {
        return toml_parse_string(pp, out, cap);
    }
    const char* p = *pp;
    size_t      pos = 0;
    while (*p && (isalnum((unsigned char)*p) || *p == '_' || *p == '-')) {
        if (pos + 1 < cap) {
            out[pos++] = *p;
        }
        p++;
    }
    if (pos == 0) {
        return false;
    }
    out[pos] = '\0';
    *pp = p;
    return true;
}

static csilk_json_t*
toml_ensure_child_object(csilk_json_t* parent, const char* key)
{
    csilk_json_t* child = csilk_json_get_object(parent, key);
    if (child && csilk_json_is_object(child)) {
        return child;
    }
    csilk_json_t* created = csilk_json_object();
    if (!created) {
        return NULL;
    }
    if (csilk_json_get(parent, key)) {
        csilk_json_replace_object(parent, key, created);
    } else {
        csilk_json_add_object(parent, key, created);
    }
    return csilk_json_get_object(parent, key);
}

static void
toml_set_object_value(csilk_json_t* obj, const char* key, csilk_json_t* val)
{
    if (!obj || !key || !key[0] || !val) {
        csilk_json_free(val);
        return;
    }
    if (csilk_json_get(obj, key)) {
        csilk_json_replace_object(obj, key, val);
    } else {
        csilk_json_add_object(obj, key, val);
    }
}

static csilk_json_t*
toml_parse_value(const char** pp, int depth)
{
    if (depth > 8) {
        return NULL;
    }
    toml_skip_ws(pp);
    const char* p = *pp;
    if (*p == '"' || *p == '\'') {
        char* buf = (char*)malloc(16384);
        if (!buf) {
            return NULL;
        }
        bool ok = toml_parse_string(&p, buf, 16384);
        if (!ok) {
            free(buf);
            return NULL;
        }
        *pp = p;
        csilk_json_t* snode = csilk_json_string_new(buf);
        free(buf);
        return snode;
    }
    if (*p == '[') {
        p++;
        csilk_json_t* arr = csilk_json_array();
        while (*p) {
            toml_skip_ws_nl_comments(&p);
            if (*p == ']') {
                p++;
                *pp = p;
                return arr;
            }
            if (*p == ',') {
                p++;
                continue;
            }
            csilk_json_t* elem = toml_parse_value(&p, depth + 1);
            if (!elem) {
                break;
            }
            csilk_json_array_append(arr, elem);
        }
        *pp = p;
        return arr;
    }
    if (*p == '{') {
        p++;
        csilk_json_t* tbl = csilk_json_object();
        while (*p) {
            toml_skip_ws(&p);
            if (*p == '}') {
                p++;
                *pp = p;
                return tbl;
            }
            if (*p == ',') {
                p++;
                continue;
            }
            char key[256];
            if (!toml_parse_key_segment(&p, key, sizeof(key))) {
                break;
            }
            toml_skip_ws(&p);
            if (*p != '=') {
                break;
            }
            p++;
            csilk_json_t* v = toml_parse_value(&p, depth + 1);
            if (!v) {
                break;
            }
            toml_set_object_value(tbl, key, v);
        }
        *pp = p;
        return tbl;
    }
    if (strncmp(p, "true", 4) == 0 &&
        (!p[4] || isspace((unsigned char)p[4]) || p[4] == ',' || p[4] == ']' || p[4] == '}' || p[4] == '#')) {
        *pp = p + 4;
        return csilk_json_bool(true);
    }
    if (strncmp(p, "false", 5) == 0 &&
        (!p[5] || isspace((unsigned char)p[5]) || p[5] == ',' || p[5] == ']' || p[5] == '}' || p[5] == '#')) {
        *pp = p + 5;
        return csilk_json_bool(false);
    }
    /* Support TOML numeric underscores (e.g. 1_000_000 -> 1000000) */
    if (*p == '-' || *p == '+' || isdigit((unsigned char)*p)) {
        char        nbuf[128];
        size_t      npos = 0;
        const char* np = p;
        bool        valid_num = true;
        while (*np && (isalnum((unsigned char)*np) || *np == '_' || *np == '.' ||
                       *np == '-' || *np == '+')) {
            if (*np == '_') {
                np++;
                continue;
            }
            if (npos + 1 >= sizeof(nbuf)) {
                valid_num = false;
                break;
            }
            nbuf[npos++] = *np++;
        }
        nbuf[npos] = '\0';
        if (valid_num && npos > 0) {
            char*  endptr = NULL;
            double dval = strtod(nbuf, &endptr);
            if (endptr && *endptr == '\0') {
                *pp = np;
                return csilk_json_number(dval);
            }
        }
    }
    /* Bare word fallback */
    const char* s = p;
    while (*p && *p != '\n' && *p != '\r' && *p != '#' && *p != ',' && *p != ']' && *p != '}') {
        p++;
    }
    size_t len = (size_t)(p - s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        len--;
    }
    if (len == 0) {
        return NULL;
    }
    char* tmp = (char*)malloc(len + 1);
    if (!tmp) {
        return NULL;
    }
    memcpy(tmp, s, len);
    tmp[len] = '\0';
    csilk_json_t* node = csilk_json_string_new(tmp);
    free(tmp);
    *pp = p;
    return node;
}

csilk_json_t*
pico_coding_toml_parse_file_ex(const char* path,
                               bool        strict,
                               bool*       out_found,
                               char*       err_buf,
                               size_t      err_cap)
{
    if (out_found) {
        *out_found = false;
    }
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!path || !path[0]) {
        return NULL;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        if (errno != ENOENT && strict && err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to open TOML config %s: %s", path, strerror(errno));
        }
        return NULL;
    }
    if (out_found) {
        *out_found = true;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        st.st_size > 512 * 1024) {
        fclose(fp);
        if (strict && err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid TOML config file: %s", path);
        }
        return NULL;
    }
    char* buf = (char*)malloc((size_t)st.st_size + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = (st.st_size > 0) ? fread(buf, 1, (size_t)st.st_size, fp) : 0;
    fclose(fp);
    buf[n] = '\0';

    csilk_json_t* root = csilk_json_object();
    csilk_json_t* cur_tbl = root;
    const char*   p = buf;
    int           line_no = 1;

    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == '#') {
            if (*p == '#') {
                while (*p && *p != '\n') {
                    p++;
                }
            } else if (*p == '\n') {
                line_no++;
                p++;
            } else {
                p++;
            }
        }
        if (!*p) {
            break;
        }
        if (*p == '[') {
            p++;
            bool is_arr_tbl = (*p == '[');
            if (is_arr_tbl) {
                p++;
            }
            char   t_segs[6][PATH_MAX];
            size_t t_cnt = 0;
            while (*p && *p != ']' && *p != '\n' && t_cnt < 6) {
                if (!toml_parse_key_segment(&p, t_segs[t_cnt], sizeof(t_segs[0]))) {
                    break;
                }
                t_cnt++;
                toml_skip_ws(&p);
                if (*p == '.') {
                    p++;
                    continue;
                }
                break;
            }
            toml_skip_ws(&p);
            bool closed_ok = is_arr_tbl ? (p[0] == ']' && p[1] == ']') : (p[0] == ']');
            if (strict && (t_cnt == 0 || !closed_ok)) {
                if (err_buf && err_cap > 0) {
                    snprintf(err_buf, err_cap, "invalid TOML table header in %s:%d", path, line_no);
                }
                csilk_json_free(root);
                free(buf);
                return NULL;
            }
            while (*p && *p != '\n') {
                p++;
            }
            if (t_cnt == 0) {
                cur_tbl = root;
                continue;
            }
            csilk_json_t* tbl = root;
            for (size_t si = 0; si + 1 < t_cnt && tbl; si++) {
                csilk_json_t* existing = csilk_json_get(tbl, t_segs[si]);
                if (existing && csilk_json_is_array(existing) &&
                    csilk_json_array_size(existing) > 0) {
                    tbl = csilk_json_array_get(existing, csilk_json_array_size(existing) - 1);
                } else {
                    tbl = toml_ensure_child_object(tbl, t_segs[si]);
                }
            }
            if (!tbl) {
                cur_tbl = root;
            } else if (is_arr_tbl) {
                const char*   leaf = t_segs[t_cnt - 1];
                csilk_json_t* arr = csilk_json_get(tbl, leaf);
                if (!arr || !csilk_json_is_array(arr)) {
                    csilk_json_t* new_arr = csilk_json_array();
                    toml_set_object_value(tbl, leaf, new_arr);
                    arr = csilk_json_get(tbl, leaf);
                }
                csilk_json_t* item = csilk_json_object();
                if (arr && item) {
                    csilk_json_array_append(arr, item);
                    cur_tbl = csilk_json_array_get(arr, csilk_json_array_size(arr) - 1);
                } else {
                    csilk_json_free(item);
                    cur_tbl = root;
                }
            } else {
                cur_tbl = toml_ensure_child_object(tbl, t_segs[t_cnt - 1]);
                if (!cur_tbl) {
                    cur_tbl = root;
                }
            }
            continue;
        }

        /* Dotted key path = value */
        char   segs[6][PATH_MAX];
        size_t scnt = 0;
        while (*p && scnt < 6) {
            if (!toml_parse_key_segment(&p, segs[scnt], sizeof(segs[0]))) {
                break;
            }
            scnt++;
            toml_skip_ws(&p);
            if (*p == '.') {
                p++;
                continue;
            }
            break;
        }
        toml_skip_ws(&p);
        if (scnt == 0 || *p != '=') {
            if (strict) {
                if (err_buf && err_cap > 0) {
                    snprintf(err_buf, err_cap, "invalid TOML assignment in %s:%d", path, line_no);
                }
                csilk_json_free(root);
                free(buf);
                return NULL;
            }
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        p++;
        csilk_json_t* val = toml_parse_value(&p, 0);
        if (strict && !val) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "invalid TOML value in %s:%d", path, line_no);
            }
            csilk_json_free(root);
            free(buf);
            return NULL;
        }
        if (val) {
            csilk_json_t* dst = cur_tbl;
            for (size_t i = 0; i + 1 < scnt && dst; i++) {
                dst = toml_ensure_child_object(dst, segs[i]);
            }
            if (dst) {
                toml_set_object_value(dst, segs[scnt - 1], val);
            } else {
                csilk_json_free(val);
            }
        }
        while (*p && *p != '\n') {
            p++;
        }
    }

    free(buf);
    return root;
}

csilk_json_t*
pico_coding_toml_parse_file(const char* path)
{
    return pico_coding_toml_parse_file_ex(path, false, NULL, NULL, 0);
}
