#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

bool mf_notification_rule_valid_category(const char* category);
bool mf_notification_rule_valid_severity(const char* severity);
bool mf_notification_rule_valid_action_url(const char* action_url);
void mf_notification_rule_sanitize_text(const char* src, char* out, size_t cap, size_t max_bytes);

#ifdef __cplusplus
}
#endif
