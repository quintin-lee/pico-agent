#pragma once

#include "services/ai/policy/path_gate.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char** items;
    int    count;
    int    cap;
} pg_toklist_t;

void pg_toklist_free(pg_toklist_t* l);
void pg_tokenize_segment(const char* seg, pg_toklist_t* toks);
int  pg_split_segments(const char* cmd, char*** out_segs, int* out_count);
int  pg_effective_index(const pg_toklist_t* toks);
void pg_command_word(const char* tok, char* out, size_t cap);
void pg_strip_quotes_copy(const char* in, char* out, size_t cap);
bool pg_segment_has_redirect(const pg_toklist_t* toks);

#ifdef __cplusplus
}
#endif
