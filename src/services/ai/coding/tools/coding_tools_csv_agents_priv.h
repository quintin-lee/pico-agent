#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define CSV_MAX_FILE_BYTES (512 * 1024)
#define CSV_MAX_COLS       32
#define CSV_MAX_ROWS       64

typedef struct {
    char*  headers[CSV_MAX_COLS];
    size_t col_count;
    char** rows[CSV_MAX_ROWS];
    size_t row_count;
} coding_tools_csv_agents_priv_table_t;

void    coding_tools_csv_agents_priv_table_free(coding_tools_csv_agents_priv_table_t* t);
int     coding_tools_csv_agents_priv_parse_text(const char*                           text,
                                                coding_tools_csv_agents_priv_table_t* out,
                                                size_t                                max_rows);
char*   coding_tools_csv_agents_priv_render_template(const char*                                 tmpl,
                                                     const coding_tools_csv_agents_priv_table_t* tbl,
                                                     size_t                                      row_idx);
void    coding_tools_csv_agents_priv_write_escaped_field(FILE* fp, const char* s);
int64_t coding_tools_csv_agents_priv_now_ms(void);
