#pragma once

#include "cli/config/coding_config.h"

#include <stddef.h>

void coding_config_requirements_priv_add_or_replace_rule(ai_exec_policy_rule_t* rules,
                                                         size_t*                count,
                                                         const char*            prefix,
                                                         ai_exec_rule_action_t  action,
                                                         const char*            justification);
