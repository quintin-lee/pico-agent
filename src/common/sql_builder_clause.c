#include "common/sql_builder_priv.h"

#include <stdarg.h>
#include <string.h>

static sql_builder_priv_core_t
clause_core(mf_sql_clause_t* cl)
{
    sql_builder_priv_core_t c = {
        .buf = cl->buf,
        .cap = sizeof(cl->buf),
        .len = &cl->len,
        .params = cl->params,
        .typed_params = cl->typed_params,
        .param_count = &cl->param_count,
        .arena = cl->arena,
        .arena_cap = sizeof(cl->arena),
        .arena_used = &cl->arena_used,
        .overflow = &cl->overflow,
    };
    return c;
}

void
mf_sql_clause_init(mf_sql_clause_t* cl)
{
    memset(cl, 0, sizeof(*cl));
}

bool
mf_sql_clause_ok(const mf_sql_clause_t* cl)
{
    return cl && !cl->overflow;
}

void
mf_sql_clause_append(mf_sql_clause_t* cl, const char* literal)
{
    if (!cl || !literal) {
        return;
    }
    sql_builder_priv_core_t c = clause_core(cl);
    sql_builder_priv_append_n(&c, literal, strlen(literal));
}

void
mf_sql_clause_appendf(mf_sql_clause_t* cl, const char* fmt, ...)
{
    if (!cl || !fmt) {
        return;
    }
    sql_builder_priv_core_t c = clause_core(cl);
    va_list                 ap;
    va_start(ap, fmt);
    sql_builder_priv_vappendf(&c, fmt, ap);
    va_end(ap);
}

void
mf_sql_clause_bind_str(mf_sql_clause_t* cl, const char* val)
{
    if (!cl) {
        return;
    }
    sql_builder_priv_core_t c = clause_core(cl);
    sql_builder_priv_bind_str(&c, val);
}

void
mf_sql_clause_bind_str_copy(mf_sql_clause_t* cl, const char* val)
{
    if (!cl) {
        return;
    }
    sql_builder_priv_core_t c = clause_core(cl);
    sql_builder_priv_bind_str_copy(&c, val);
}

void
mf_sql_clause_bind_end_of_day(mf_sql_clause_t* cl, const char* date)
{
    if (!cl) {
        return;
    }
    char                    out[20];
    sql_builder_priv_core_t c = clause_core(cl);
    sql_builder_priv_bind_str_copy(&c, mf_sql_end_of_day(date, out));
}

void
mf_sql_clause_bind_i64(mf_sql_clause_t* cl, int64_t val)
{
    if (!cl) {
        return;
    }
    sql_builder_priv_core_t c = clause_core(cl);
    sql_builder_priv_bind_i64(&c, "%lld", val);
}

void
mf_sql_clause_bind_int(mf_sql_clause_t* cl, int val)
{
    if (!cl) {
        return;
    }
    sql_builder_priv_core_t c = clause_core(cl);
    sql_builder_priv_bind_i64(&c, "%d", (int64_t)val);
}

void
mf_sql_clause_bind_f64(mf_sql_clause_t* cl, const char* fmt, double val)
{
    if (!cl || !fmt) {
        if (cl) {
            cl->overflow = true;
        }
        return;
    }
    sql_builder_priv_core_t c = clause_core(cl);
    sql_builder_priv_bind_f64(&c, fmt, val);
}

void
mf_sql_clause_append_in_i64(mf_sql_clause_t* cl, const int64_t* ids, int count)
{
    if (!cl) {
        return;
    }
    sql_builder_priv_core_t c = clause_core(cl);
    sql_builder_priv_append_in_i64(&c, ids, count);
}

void
mf_sql_clause_append_in_str(mf_sql_clause_t* cl, const char* const* vals, int count)
{
    if (!cl) {
        return;
    }
    sql_builder_priv_core_t c = clause_core(cl);
    sql_builder_priv_append_in_str(&c, vals, count);
}

void
mf_sql_append_clause(mf_sql_builder_t* b, const mf_sql_clause_t* cl)
{
    if (!b || !cl) {
        if (b) {
            b->overflow = true;
        }
        return;
    }
    if (b->overflow || cl->overflow) {
        b->overflow = true;
        return;
    }
    sql_builder_priv_core_t bc = sql_builder_priv_builder_core(b);
    sql_builder_priv_append_n(&bc, cl->buf, cl->len);
    for (int i = 0; i < cl->param_count && !b->overflow; i++) {
        const char*      p = cl->params[i];
        csilk_db_param_t tp = cl->typed_params[i];
        if (tp.kind == CSILK_DB_PARAM_TEXT) {
            if (p >= cl->arena && p < cl->arena + cl->arena_used) {
                sql_builder_priv_bind_str_copy(&bc, p);
            } else {
                sql_builder_priv_bind_str(&bc, p);
            }
        } else {
            const char* copied =
                (p && p >= cl->arena && p < cl->arena + cl->arena_used)
                    ? sql_builder_priv_arena_copy_n(&bc, p, strlen(p) + 1)
                    : p;
            if (!*bc.overflow) {
                sql_builder_priv_bind_typed(&bc, copied, tp);
            }
        }
    }
}
