#include "services/ai/coding/tools/coding_tools_csv_agents_priv.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void
coding_tools_csv_agents_priv_table_free(coding_tools_csv_agents_priv_table_t* t)
{
    if (!t) {
        return;
    }
    for (size_t c = 0; c < t->col_count; c++) {
        free(t->headers[c]);
    }
    for (size_t r = 0; r < t->row_count; r++) {
        if (t->rows[r]) {
            for (size_t c = 0; c < t->col_count; c++) {
                free(t->rows[r][c]);
            }
            free(t->rows[r]);
        }
    }
    memset(t, 0, sizeof(*t));
}

static bool
csv_parse_field(const char** pp, char** out_val, bool* out_eol, bool* out_eof)
{
    const char* p = *pp;
    *out_eol = false;
    *out_eof = false;
    *out_val = NULL;

    size_t cap = 64;
    size_t len = 0;
    char*  buf = (char*)malloc(cap);
    if (!buf) {
        return false;
    }
    bool in_quotes = false;
    if (*p == '"') {
        in_quotes = true;
        p++;
    }
    while (*p) {
        char ch = *p;
        if (in_quotes) {
            if (ch == '"') {
                if (p[1] == '"') {
                    ch = '"';
                    p += 2;
                } else {
                    in_quotes = false;
                    p++;
                    continue;
                }
            } else {
                p++;
            }
        } else {
            if (ch == ',') {
                p++;
                break;
            }
            if (ch == '\r') {
                p++;
                if (*p == '\n') {
                    p++;
                }
                *out_eol = true;
                break;
            }
            if (ch == '\n') {
                p++;
                *out_eol = true;
                break;
            }
            p++;
        }
        if (len + 2 > cap) {
            cap *= 2;
            char* nb = (char*)realloc(buf, cap);
            if (!nb) {
                free(buf);
                return false;
            }
            buf = nb;
        }
        buf[len++] = ch;
    }
    if (*p == '\0' && !*out_eol) {
        *out_eof = true;
    }
    buf[len] = '\0';
    *pp = p;
    *out_val = buf;
    return true;
}

int
coding_tools_csv_agents_priv_parse_text(const char*                           text,
                                        coding_tools_csv_agents_priv_table_t* out,
                                        size_t                                max_rows)
{
    memset(out, 0, sizeof(*out));
    if (!text || !text[0]) {
        return -1;
    }
    if (max_rows == 0 || max_rows > CSV_MAX_ROWS) {
        max_rows = CSV_MAX_ROWS;
    }
    const char* p = text;
    /* Skip UTF-8 BOM if present */
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
        p += 3;
    }

    /* Header row */
    while (*p && out->col_count < CSV_MAX_COLS) {
        char* val = NULL;
        bool  eol = false;
        bool  eof = false;
        if (!csv_parse_field(&p, &val, &eol, &eof)) {
            coding_tools_csv_agents_priv_table_free(out);
            return -1;
        }
        out->headers[out->col_count++] = val;
        if (eol || eof) {
            break;
        }
    }
    if (out->col_count == 0) {
        return -1;
    }

    /* Data rows */
    while (*p && out->row_count < max_rows) {
        if (*p == '\r' || *p == '\n') {
            p++;
            continue;
        }
        char** row = (char**)calloc(out->col_count, sizeof(char*));
        if (!row) {
            coding_tools_csv_agents_priv_table_free(out);
            return -1;
        }
        size_t c = 0;
        bool   eol = false;
        bool   eof = false;
        while (c < out->col_count) {
            char* val = NULL;
            if (!csv_parse_field(&p, &val, &eol, &eof)) {
                for (size_t k = 0; k < c; k++) free(row[k]);
                free(row);
                coding_tools_csv_agents_priv_table_free(out);
                return -1;
            }
            row[c++] = val;
            if (eol || eof) {
                break;
            }
        }
        /* Consume any extra columns beyond col_count on this line */
        while (!eol && !eof && *p) {
            char* drop = NULL;
            if (!csv_parse_field(&p, &drop, &eol, &eof)) {
                break;
            }
            free(drop);
        }
        for (; c < out->col_count; c++) {
            row[c] = strdup("");
        }
        out->rows[out->row_count++] = row;
    }
    return 0;
}

char*
coding_tools_csv_agents_priv_render_template(const char*                                 tmpl,
                                             const coding_tools_csv_agents_priv_table_t* tbl,
                                             size_t                                      row_idx)
{
    size_t cap = strlen(tmpl) + 256;
    size_t len = 0;
    char*  out = (char*)malloc(cap);
    if (!out) {
        return NULL;
    }
    const char* p = tmpl;
    while (*p) {
        if (*p == '{') {
            const char* end = strchr(p + 1, '}');
            if (end && end > p + 1 && (size_t)(end - (p + 1)) < 128) {
                char   key[128];
                size_t klen = (size_t)(end - (p + 1));
                memcpy(key, p + 1, klen);
                key[klen] = '\0';
                const char* repl = NULL;
                for (size_t c = 0; c < tbl->col_count; c++) {
                    if (tbl->headers[c] && strcmp(tbl->headers[c], key) == 0) {
                        repl = tbl->rows[row_idx][c] ? tbl->rows[row_idx][c] : "";
                        break;
                    }
                }
                if (repl) {
                    size_t rlen = strlen(repl);
                    while (len + rlen + 1 > cap) {
                        cap *= 2;
                        char* nb = (char*)realloc(out, cap);
                        if (!nb) {
                            free(out);
                            return NULL;
                        }
                        out = nb;
                    }
                    memcpy(out + len, repl, rlen);
                    len += rlen;
                    p = end + 1;
                    continue;
                }
            }
        }
        if (len + 2 > cap) {
            cap *= 2;
            char* nb = (char*)realloc(out, cap);
            if (!nb) {
                free(out);
                return NULL;
            }
            out = nb;
        }
        out[len++] = *p++;
    }
    out[len] = '\0';
    return out;
}

void
coding_tools_csv_agents_priv_write_escaped_field(FILE* fp, const char* s)
{
    if (!s) {
        return;
    }
    bool need_q = false;
    for (const char* p = s; *p; p++) {
        if (*p == ',' || *p == '"' || *p == '\n' || *p == '\r') {
            need_q = true;
            break;
        }
    }
    if (!need_q) {
        fputs(s, fp);
        return;
    }
    fputc('"', fp);
    for (const char* p = s; *p; p++) {
        if (*p == '"') {
            fputs("\"\"", fp);
        } else {
            fputc(*p, fp);
        }
    }
    fputc('"', fp);
}

int64_t
coding_tools_csv_agents_priv_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}
