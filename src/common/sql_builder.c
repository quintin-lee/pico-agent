#include "common/sql_builder_priv.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

sql_builder_priv_core_t
sql_builder_priv_builder_core(mf_sql_builder_t* b)
{
    sql_builder_priv_core_t c = {
        .buf = b->buf,
        .cap = b->cap,
        .len = &b->len,
        .params = b->params,
        .typed_params = b->typed_params,
        .param_count = &b->param_count,
        .arena = b->arena,
        .arena_cap = sizeof(b->arena),
        .arena_used = &b->arena_used,
        .overflow = &b->overflow,
    };
    return c;
}

void
sql_builder_priv_append_n(sql_builder_priv_core_t* c, const char* s, size_t n)
{
    if (*c->overflow || !s) {
        return;
    }
    if (n == 0) {
        return;
    }
    if (*c->len + n >= c->cap) {
        *c->overflow = true;
        return;
    }
    memcpy(c->buf + *c->len, s, n);
    *c->len += n;
    c->buf[*c->len] = '\0';
}

void
sql_builder_priv_vappendf(sql_builder_priv_core_t* c, const char* fmt, va_list ap)
{
    if (*c->overflow || !fmt) {
        return;
    }
    size_t avail = c->cap - *c->len;
    int    n = vsnprintf(c->buf + *c->len, avail, fmt, ap);
    if (n < 0 || (size_t)n >= avail) {
        c->buf[*c->len] = '\0';
        *c->overflow = true;
        return;
    }
    *c->len += (size_t)n;
}

void
sql_builder_priv_bind_typed(sql_builder_priv_core_t* c,
                            const char*              str_val,
                            csilk_db_param_t         typed_val)
{
    if (*c->overflow) {
        return;
    }
    if (*c->param_count >= MF_SQL_MAX_PARAMS) {
        *c->overflow = true;
        return;
    }
    int idx = (*c->param_count)++;
    c->params[idx] = str_val ? str_val : "";
    c->params[*c->param_count] = NULL;
    c->typed_params[idx] = typed_val;
    c->typed_params[*c->param_count] = csilk_db_params_end();
}

void
sql_builder_priv_bind_str(sql_builder_priv_core_t* c, const char* val)
{
    const char* s = val ? val : "";
    sql_builder_priv_bind_typed(
        c, s, (csilk_db_param_t){.kind = CSILK_DB_PARAM_TEXT, .text_val = s});
}

const char*
sql_builder_priv_arena_copy_n(sql_builder_priv_core_t* c, const char* src, size_t need)
{
    if (*c->overflow) {
        return NULL;
    }
    if (*c->arena_used + need > c->arena_cap) {
        *c->overflow = true;
        return NULL;
    }
    char* dst = c->arena + *c->arena_used;
    memcpy(dst, src, need);
    *c->arena_used += need;
    return dst;
}

void
sql_builder_priv_bind_str_copy(sql_builder_priv_core_t* c, const char* val)
{
    const char* src = val ? val : "";
    const char* dst = sql_builder_priv_arena_copy_n(c, src, strlen(src) + 1);
    if (dst) {
        sql_builder_priv_bind_str(c, dst);
    }
}

void
sql_builder_priv_bind_i64(sql_builder_priv_core_t* c, const char* fmt, int64_t val)
{
    if (*c->overflow) {
        return;
    }
    char tmp[64];
    int  n = snprintf(tmp, sizeof(tmp), fmt, (long long)val);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        *c->overflow = true;
        return;
    }
    const char* dst = sql_builder_priv_arena_copy_n(c, tmp, (size_t)n + 1);
    if (dst) {
        sql_builder_priv_bind_typed(
            c, dst, (csilk_db_param_t){.kind = CSILK_DB_PARAM_INT64, .int64_val = val});
    }
}

void
sql_builder_priv_bind_f64(sql_builder_priv_core_t* c, const char* fmt, double val)
{
    if (*c->overflow) {
        return;
    }
    char tmp[64];
    int  n = snprintf(tmp, sizeof(tmp), fmt, val);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        *c->overflow = true;
        return;
    }
    const char* dst = sql_builder_priv_arena_copy_n(c, tmp, (size_t)n + 1);
    if (dst) {
        sql_builder_priv_bind_typed(
            c, dst, (csilk_db_param_t){.kind = CSILK_DB_PARAM_DOUBLE, .double_val = val});
    }
}

void
sql_builder_priv_append_in_i64(sql_builder_priv_core_t* c, const int64_t* ids, int count)
{
    if (*c->overflow) {
        return;
    }
    if (!ids || count <= 0) {
        *c->overflow = true;
        return;
    }
    sql_builder_priv_append_n(c, "(", 1);
    for (int i = 0; i < count; i++) {
        sql_builder_priv_append_n(c, i == 0 ? "?" : ",?", i == 0 ? 1 : 2);
        sql_builder_priv_bind_i64(c, "%lld", ids[i]);
    }
    sql_builder_priv_append_n(c, ")", 1);
}

void
sql_builder_priv_append_in_str(sql_builder_priv_core_t* c, const char* const* vals, int count)
{
    if (*c->overflow) {
        return;
    }
    if (!vals || count <= 0) {
        *c->overflow = true;
        return;
    }
    sql_builder_priv_append_n(c, "(", 1);
    for (int i = 0; i < count; i++) {
        sql_builder_priv_append_n(c, i == 0 ? "?" : ",?", i == 0 ? 1 : 2);
        sql_builder_priv_bind_str_copy(c, vals[i]);
    }
    sql_builder_priv_append_n(c, ")", 1);
}

void
mf_sql_init(mf_sql_builder_t* b, char* buf, size_t cap)
{
    memset(b, 0, sizeof(*b));
    b->buf = buf;
    b->cap = cap;
    if (!buf || cap == 0) {
        b->overflow = true;
        return;
    }
    b->buf[0] = '\0';
}

bool
mf_sql_ok(const mf_sql_builder_t* b)
{
    return b && !b->overflow;
}

const char*
mf_sql_str(const mf_sql_builder_t* b)
{
    if (!b || !b->buf || b->overflow) {
        return "";
    }
    return b->buf;
}

const char**
mf_sql_params(mf_sql_builder_t* b)
{
    static const char* empty[1] = {NULL};
    if (!b || b->overflow) {
        return empty;
    }
    b->params[b->param_count] = NULL;
    return b->params;
}

const csilk_db_param_t*
mf_sql_typed_params(mf_sql_builder_t* b)
{
    static const csilk_db_param_t empty[1] = {
        {.kind = (csilk_db_param_kind_t)(CSILK_DB_PARAM_NULL + 1),
         .int64_val = 0,
         .double_val = 0.0,
         .text_val = NULL}};
    if (!b || b->overflow) {
        return empty;
    }
    b->typed_params[b->param_count] = csilk_db_params_end();
    return b->typed_params;
}

int
mf_sql_param_count(const mf_sql_builder_t* b)
{
    return b ? b->param_count : 0;
}

void
mf_sql_append(mf_sql_builder_t* b, const char* literal)
{
    if (!b || !literal) {
        return;
    }
    sql_builder_priv_core_t c = sql_builder_priv_builder_core(b);
    sql_builder_priv_append_n(&c, literal, strlen(literal));
}

void
mf_sql_appendf(mf_sql_builder_t* b, const char* fmt, ...)
{
    if (!b || !fmt) {
        return;
    }
    sql_builder_priv_core_t c = sql_builder_priv_builder_core(b);
    va_list                 ap;
    va_start(ap, fmt);
    sql_builder_priv_vappendf(&c, fmt, ap);
    va_end(ap);
}

void
mf_sql_bind_str(mf_sql_builder_t* b, const char* val)
{
    if (!b) {
        return;
    }
    sql_builder_priv_core_t c = sql_builder_priv_builder_core(b);
    sql_builder_priv_bind_str(&c, val);
}

void
mf_sql_bind_str_copy(mf_sql_builder_t* b, const char* val)
{
    if (!b) {
        return;
    }
    sql_builder_priv_core_t c = sql_builder_priv_builder_core(b);
    sql_builder_priv_bind_str_copy(&c, val);
}

void
mf_sql_bind_end_of_day(mf_sql_builder_t* b, const char* date)
{
    if (!b) {
        return;
    }
    char                    out[20];
    sql_builder_priv_core_t c = sql_builder_priv_builder_core(b);
    sql_builder_priv_bind_str_copy(&c, mf_sql_end_of_day(date, out));
}

void
mf_sql_bind_i64(mf_sql_builder_t* b, int64_t val)
{
    if (!b) {
        return;
    }
    sql_builder_priv_core_t c = sql_builder_priv_builder_core(b);
    sql_builder_priv_bind_i64(&c, "%lld", val);
}

void
mf_sql_bind_int(mf_sql_builder_t* b, int val)
{
    if (!b) {
        return;
    }
    sql_builder_priv_core_t c = sql_builder_priv_builder_core(b);
    sql_builder_priv_bind_i64(&c, "%d", (int64_t)val);
}

void
mf_sql_bind_f64(mf_sql_builder_t* b, const char* fmt, double val)
{
    if (!b || !fmt) {
        if (b) {
            b->overflow = true;
        }
        return;
    }
    sql_builder_priv_core_t c = sql_builder_priv_builder_core(b);
    sql_builder_priv_bind_f64(&c, fmt, val);
}

void
mf_sql_append_in_i64(mf_sql_builder_t* b, const int64_t* ids, int count)
{
    if (!b) {
        return;
    }
    sql_builder_priv_core_t c = sql_builder_priv_builder_core(b);
    sql_builder_priv_append_in_i64(&c, ids, count);
}

void
mf_sql_append_in_str(mf_sql_builder_t* b, const char* const* vals, int count)
{
    if (!b) {
        return;
    }
    sql_builder_priv_core_t c = sql_builder_priv_builder_core(b);
    sql_builder_priv_append_in_str(&c, vals, count);
}

static void
append_set_prefix(mf_sql_builder_t* b, bool* has_set)
{
    if (!has_set) {
        b->overflow = true;
        return;
    }
    if (*has_set) {
        mf_sql_append(b, ", ");
    }
    *has_set = true;
}

void
mf_sql_set_str(mf_sql_builder_t* b, bool* has_set, const char* col, const char* val)
{
    if (!b || !col) {
        if (b) {
            b->overflow = true;
        }
        return;
    }
    append_set_prefix(b, has_set);
    mf_sql_appendf(b, "%s=?", col);
    mf_sql_bind_str(b, val);
}

void
mf_sql_set_i64(mf_sql_builder_t* b, bool* has_set, const char* col, int64_t val)
{
    if (!b || !col) {
        if (b) {
            b->overflow = true;
        }
        return;
    }
    append_set_prefix(b, has_set);
    mf_sql_appendf(b, "%s=?", col);
    mf_sql_bind_i64(b, val);
}

void
mf_sql_set_raw(mf_sql_builder_t* b, bool* has_set, const char* assignment)
{
    if (!b || !assignment) {
        if (b) {
            b->overflow = true;
        }
        return;
    }
    append_set_prefix(b, has_set);
    mf_sql_append(b, assignment);
}

const char*
mf_sql_end_of_day(const char* date, char out[20])
{
    if (date == NULL || strlen(date) != 10 || date[4] != '-' || date[7] != '-') {
        return date;
    }
    snprintf(out, 20, "%s 23:59:59", date);
    return out;
}
