#pragma once

#include "services/ai/tools/tool_router.h"
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char** keywords; /* Keyword string array (default rules point to static area, data-driven rules point to heap) */
    size_t       keyword_count;
    uint32_t     mask; /* Target group bitmask (allows AI_TOOL_GROUP_ALL) */
} tool_router_priv_rule_t;

typedef struct {
    tool_router_priv_rule_t* rules; /* Heap-allocated; may be 0 entries only in replace_defaults mode */
    size_t                   rule_count;
    bool                     replace_defaults;
} tool_router_priv_set_t;

/* Data-driven rule state: published tool_router_priv_set_t contents are immutable; replacement/clearing only happens under lock */
extern pthread_mutex_t         tool_router_priv_rules_lock;
extern tool_router_priv_set_t* tool_router_priv_loaded_set;
extern bool                    tool_router_priv_rules_settled;

void tool_router_priv_rules_ensure_file_loaded(void);
