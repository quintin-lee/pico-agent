#pragma once

#include "services/ai/coding/context/coding_context.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

#define CODING_AGENTS_MD_DEFAULT_MAX_BYTES 32768
#define CODING_AGENTS_MD_MIN_BYTES         4096
#define CODING_AGENTS_MD_MAX_BYTES         131072
#define CODING_MAX_INSTRUCTION_FILES       34

size_t coding_context_priv_effective_doc_budget(void);
void   coding_context_priv_copy_prompt_overrides(char*  out_pers,
                                                 size_t pers_cap,
                                                 char*  out_verb,
                                                 size_t verb_cap,
                                                 char*  out_dev_inst,
                                                 size_t dev_cap,
                                                 char*  out_mod_inst_path,
                                                 size_t mod_cap);
void   coding_context_priv_get_memories_config(bool* out_enabled, int* out_max_bytes);
