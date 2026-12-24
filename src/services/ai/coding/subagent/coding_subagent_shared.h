/* coding_subagent_shared.h -- string helpers shared between coding_subagent.c
   and coding_subagent_routing.c; definitions live in coding_subagent.c. */
#ifndef PICO_CODING_SUBAGENT_SHARED_H
#define PICO_CODING_SUBAGENT_SHARED_H

#include <stdbool.h>
#include <stddef.h>

void   coding_sa_set_err(char* buf, size_t cap, const char* msg);
char*  coding_sa_trim_inplace(char* s);
void   coding_sa_strip_quotes_inplace(char* s);
void   coding_sa_append_csv_token(char* dst, size_t cap, const char* tok);
bool   coding_sa_get_pico_home_sa(char* out, size_t cap);
bool   coding_sa_is_valid_agent_name(const char* name);
int    coding_sa_mkdir_p_local(const char* dir);

#endif /* PICO_CODING_SUBAGENT_SHARED_H */
