#pragma once

/**
 * @file sql_builder.h
 * @brief Unified parameterized dynamic SQL builder for repositories.
 *
 * Combines SQL text construction, parameter array binding (NULL-terminated for
 * csilk_db_*_param), internal formatted-scalar storage, and sticky overflow
 * detection so truncated SQL or misaligned parameter arrays fail closed.
 */

#include "csilk/drivers/db.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MF_SQL_MAX_PARAMS 64
#define MF_SQL_ARENA_CAP 2048
#define MF_SQL_CLAUSE_CAP 2048

typedef struct {
    char*            buf;
    size_t           cap;
    size_t           len;
    const char*      params[MF_SQL_MAX_PARAMS + 1];
    csilk_db_param_t typed_params[MF_SQL_MAX_PARAMS + 1];
    int              param_count;
    char             arena[MF_SQL_ARENA_CAP];
    size_t           arena_used;
    bool             overflow;
} mf_sql_builder_t;

typedef struct {
    char             buf[MF_SQL_CLAUSE_CAP];
    size_t           len;
    const char*      params[MF_SQL_MAX_PARAMS + 1];
    csilk_db_param_t typed_params[MF_SQL_MAX_PARAMS + 1];
    int              param_count;
    char             arena[MF_SQL_ARENA_CAP];
    size_t           arena_used;
    bool             overflow;
} mf_sql_clause_t;

void                    mf_sql_init(mf_sql_builder_t* b, char* buf, size_t cap);
bool                    mf_sql_ok(const mf_sql_builder_t* b);
const char*             mf_sql_str(const mf_sql_builder_t* b);
const char**            mf_sql_params(mf_sql_builder_t* b);
const csilk_db_param_t* mf_sql_typed_params(mf_sql_builder_t* b);
int                     mf_sql_param_count(const mf_sql_builder_t* b);

void mf_sql_append(mf_sql_builder_t* b, const char* literal);
void mf_sql_appendf(mf_sql_builder_t* b, const char* fmt, ...)
    __attribute__((format(printf, 2, 3)));

void mf_sql_bind_str(mf_sql_builder_t* b, const char* val);
void mf_sql_bind_str_copy(mf_sql_builder_t* b, const char* val);
void mf_sql_bind_i64(mf_sql_builder_t* b, int64_t val);
void mf_sql_bind_int(mf_sql_builder_t* b, int val);
void mf_sql_bind_f64(mf_sql_builder_t* b, const char* fmt, double val);

void mf_sql_append_in_i64(mf_sql_builder_t* b, const int64_t* ids, int count);
void mf_sql_append_in_str(mf_sql_builder_t* b, const char* const* vals, int count);

void mf_sql_set_str(mf_sql_builder_t* b, bool* has_set, const char* col, const char* val);
void mf_sql_set_i64(mf_sql_builder_t* b, bool* has_set, const char* col, int64_t val);
void mf_sql_set_raw(mf_sql_builder_t* b, bool* has_set, const char* assignment);

void mf_sql_clause_init(mf_sql_clause_t* c);
bool mf_sql_clause_ok(const mf_sql_clause_t* c);
void mf_sql_clause_append(mf_sql_clause_t* c, const char* literal);
void mf_sql_clause_appendf(mf_sql_clause_t* c, const char* fmt, ...)
    __attribute__((format(printf, 2, 3)));

void mf_sql_clause_bind_str(mf_sql_clause_t* c, const char* val);
void mf_sql_clause_bind_str_copy(mf_sql_clause_t* c, const char* val);
void mf_sql_clause_bind_i64(mf_sql_clause_t* c, int64_t val);
void mf_sql_clause_bind_int(mf_sql_clause_t* c, int val);
void mf_sql_clause_bind_f64(mf_sql_clause_t* c, const char* fmt, double val);

void mf_sql_clause_append_in_i64(mf_sql_clause_t* c, const int64_t* ids, int count);
void mf_sql_clause_append_in_str(mf_sql_clause_t* c, const char* const* vals, int count);

void mf_sql_append_clause(mf_sql_builder_t* b, const mf_sql_clause_t* c);

/**
 * Normalize an inclusive end-date bound so that records carrying a time on the
 * same day are not excluded.
 *
 *   "2026-10-01"          -> "2026-10-01 23:59:59"
 *   "2026-10-01 14:30:00" -> unchanged (caller supplied an explicit time)
 *   NULL / empty          -> unchanged
 *
 * The returned pointer is `out` for date-only inputs and `date` otherwise.
 * Prefer `mf_sql_bind_end_of_day` / `mf_sql_clause_bind_end_of_day` (which copy
 * into the builder/clause arena) so callers never retain a dangling pointer to
 * a block-scoped `out` buffer. If calling `mf_sql_end_of_day` directly, pair it
 * with `mf_sql_*_bind_str_copy` or keep `out` alive until query execution.
 */
const char* mf_sql_end_of_day(const char* date, char out[20]);

void mf_sql_bind_end_of_day(mf_sql_builder_t* b, const char* date);
void mf_sql_clause_bind_end_of_day(mf_sql_clause_t* c, const char* date);
