#pragma once

#include "common/sql_builder.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char*             buf;
    size_t            cap;
    size_t*           len;
    const char**      params;
    csilk_db_param_t* typed_params;
    int*              param_count;
    char*             arena;
    size_t            arena_cap;
    size_t*           arena_used;
    bool*             overflow;
} sql_builder_priv_core_t;

sql_builder_priv_core_t sql_builder_priv_builder_core(mf_sql_builder_t* b);
void                    sql_builder_priv_append_n(sql_builder_priv_core_t* c, const char* s, size_t n);
void                    sql_builder_priv_vappendf(sql_builder_priv_core_t* c, const char* fmt, va_list ap);
void                    sql_builder_priv_bind_typed(sql_builder_priv_core_t* c,
                                                    const char*              str_val,
                                                    csilk_db_param_t         typed_val);
void                    sql_builder_priv_bind_str(sql_builder_priv_core_t* c, const char* val);
const char*             sql_builder_priv_arena_copy_n(sql_builder_priv_core_t* c,
                                                      const char*              src,
                                                      size_t                   need);
void                    sql_builder_priv_bind_str_copy(sql_builder_priv_core_t* c, const char* val);
void                    sql_builder_priv_bind_i64(sql_builder_priv_core_t* c, const char* fmt, int64_t val);
void                    sql_builder_priv_bind_f64(sql_builder_priv_core_t* c, const char* fmt, double val);
void                    sql_builder_priv_append_in_i64(sql_builder_priv_core_t* c,
                                                       const int64_t*           ids,
                                                       int                      count);
void                    sql_builder_priv_append_in_str(sql_builder_priv_core_t* c,
                                                       const char* const*       vals,
                                                       int                      count);
