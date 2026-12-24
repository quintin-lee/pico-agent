#include "services/ai/coding/context/coding_types.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

ai_sandbox_mode_t
ai_sandbox_mode_from_string(const char* str)
{
    if (!str || !str[0]) {
        return AI_SANDBOX_WORKSPACE_WRITE;
    }
    if (strcasecmp(str, "read-only") == 0 || strcasecmp(str, "read_only") == 0 ||
        strcasecmp(str, "readonly") == 0) {
        return AI_SANDBOX_READ_ONLY;
    }
    if (strcasecmp(str, "danger-full-access") == 0 ||
        strcasecmp(str, "danger_full_access") == 0 || strcasecmp(str, "full-access") == 0 ||
        strcasecmp(str, "full") == 0) {
        return AI_SANDBOX_DANGER_FULL_ACCESS;
    }
    return AI_SANDBOX_WORKSPACE_WRITE;
}

const char*
ai_sandbox_mode_to_string(ai_sandbox_mode_t mode)
{
    switch (mode) {
    case AI_SANDBOX_READ_ONLY:
        return "read-only";
    case AI_SANDBOX_WORKSPACE_WRITE:
        return "workspace-write";
    case AI_SANDBOX_DANGER_FULL_ACCESS:
        return "danger-full-access";
    default:
        return "workspace-write";
    }
}

ai_approval_policy_t
ai_approval_policy_from_string(const char* str)
{
    if (!str || !str[0]) {
        return AI_APPROVAL_ON_REQUEST;
    }
    if (strcasecmp(str, "untrusted") == 0) {
        return AI_APPROVAL_UNTRUSTED;
    }
    if (strcasecmp(str, "on-failure") == 0 || strcasecmp(str, "on_failure") == 0) {
        return AI_APPROVAL_ON_FAILURE;
    }
    if (strcasecmp(str, "never") == 0) {
        return AI_APPROVAL_NEVER;
    }
    return AI_APPROVAL_ON_REQUEST;
}

const char*
ai_approval_policy_to_string(ai_approval_policy_t policy)
{
    switch (policy) {
    case AI_APPROVAL_UNTRUSTED:
        return "untrusted";
    case AI_APPROVAL_ON_REQUEST:
        return "on-request";
    case AI_APPROVAL_ON_FAILURE:
        return "on-failure";
    case AI_APPROVAL_NEVER:
        return "never";
    default:
        return "on-request";
    }
}

ai_approval_decision_t
ai_approval_decision_from_string(const char* str)
{
    if (!str || !str[0]) {
        return AI_APPROVAL_DENY;
    }
    if (strcasecmp(str, "allow_once") == 0 || strcasecmp(str, "allow-once") == 0 ||
        strcasecmp(str, "allow") == 0 || strcasecmp(str, "once") == 0) {
        return AI_APPROVAL_ALLOW_ONCE;
    }
    if (strcasecmp(str, "allow_session") == 0 || strcasecmp(str, "allow-session") == 0 ||
        strcasecmp(str, "session") == 0) {
        return AI_APPROVAL_ALLOW_SESSION;
    }
    return AI_APPROVAL_DENY;
}

const char*
ai_approval_decision_to_string(ai_approval_decision_t decision)
{
    switch (decision) {
    case AI_APPROVAL_ALLOW_ONCE:
        return "allow_once";
    case AI_APPROVAL_ALLOW_SESSION:
        return "allow_session";
    case AI_APPROVAL_DENY:
    default:
        return "deny";
    }
}

ai_env_policy_mode_t
ai_env_policy_mode_from_string(const char* str)
{
    if (!str || !str[0]) {
        return AI_ENV_POLICY_CORE;
    }
    if (strcasecmp(str, "all") == 0) {
        return AI_ENV_POLICY_ALL;
    }
    if (strcasecmp(str, "none") == 0 || strcasecmp(str, "minimal") == 0) {
        return AI_ENV_POLICY_NONE;
    }
    return AI_ENV_POLICY_CORE;
}

const char*
ai_env_policy_mode_to_string(ai_env_policy_mode_t mode)
{
    switch (mode) {
    case AI_ENV_POLICY_ALL:
        return "all";
    case AI_ENV_POLICY_NONE:
        return "none";
    case AI_ENV_POLICY_CORE:
    default:
        return "core";
    }
}

void
ai_approval_session_cache_init(ai_approval_session_cache_t* cache)
{
    if (!cache) {
        return;
    }
    memset(cache, 0, sizeof(*cache));
    pthread_mutex_init(&cache->lock, NULL);
    cache->initialized = true;
}

bool
ai_approval_session_cache_contains(ai_approval_session_cache_t* cache, const char* key)
{
    if (!cache || !cache->initialized || !key || !key[0]) {
        return false;
    }
    bool found = false;
    pthread_mutex_lock(&cache->lock);
    for (size_t i = 0; i < cache->count; i++) {
        if (strcmp(cache->entries[i], key) == 0) {
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&cache->lock);
    return found;
}

void
ai_approval_session_cache_add(ai_approval_session_cache_t* cache, const char* key)
{
    if (!cache || !cache->initialized || !key || !key[0]) {
        return;
    }
    pthread_mutex_lock(&cache->lock);
    for (size_t i = 0; i < cache->count; i++) {
        if (strcmp(cache->entries[i], key) == 0) {
            pthread_mutex_unlock(&cache->lock);
            return;
        }
    }
    if (cache->count < AI_APPROVAL_CACHE_MAX) {
        snprintf(cache->entries[cache->count], AI_APPROVAL_KEY_LEN, "%s", key);
        cache->count++;
    }
    pthread_mutex_unlock(&cache->lock);
}

void
ai_approval_session_cache_clear(ai_approval_session_cache_t* cache)
{
    if (!cache || !cache->initialized) {
        return;
    }
    pthread_mutex_lock(&cache->lock);
    cache->count = 0;
    memset(cache->entries, 0, sizeof(cache->entries));
    pthread_mutex_unlock(&cache->lock);
}

void
ai_approval_session_cache_free(ai_approval_session_cache_t* cache)
{
    if (!cache || !cache->initialized) {
        return;
    }
    pthread_mutex_destroy(&cache->lock);
    cache->initialized = false;
    cache->count = 0;
}
