#pragma once

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AI_SANDBOX_READ_ONLY = 0,
    AI_SANDBOX_WORKSPACE_WRITE = 1,
    AI_SANDBOX_DANGER_FULL_ACCESS = 2
} ai_sandbox_mode_t;

typedef enum {
    AI_APPROVAL_UNTRUSTED = 0,
    AI_APPROVAL_ON_REQUEST = 1,
    AI_APPROVAL_ON_FAILURE = 2,
    AI_APPROVAL_NEVER = 3
} ai_approval_policy_t;

typedef enum {
    AI_APPROVAL_DENY = 0,
    AI_APPROVAL_ALLOW_ONCE = 1,
    AI_APPROVAL_ALLOW_SESSION = 2
} ai_approval_decision_t;

typedef struct {
    char request_id[64];
    char tool_name[64];
    char summary[256];
    char command[1024];
    char path[1024];
    char reason[256];
    char diff_preview[4096];
} ai_approval_request_t;

typedef void (*ai_coding_output_cb)(const char* stream, const char* chunk, void* udata);
typedef void (*ai_coding_plan_cb)(const char* call_id, const char* plan_json, void* udata);

#define AI_MAX_EXTRA_WRITABLE_DIRS 8
#define AI_APPROVAL_CACHE_MAX 64
#define AI_APPROVAL_KEY_LEN 128
#define AI_CODING_DEFAULT_MAX_TURNS 200
#define AI_CODING_MAX_TURNS_LIMIT 1000
#define AI_CODING_DEFAULT_MAX_SEGMENTS 10
#define AI_CODING_MAX_SEGMENTS_LIMIT 100

typedef enum {
    AI_EXEC_RULE_NONE = 0,
    AI_EXEC_RULE_ALLOW = 1,
    AI_EXEC_RULE_PROMPT = 2,
    AI_EXEC_RULE_FORBID = 3
} ai_exec_rule_action_t;

#define AI_MAX_EXEC_POLICY_RULES 64

typedef struct {
    char                  prefix[128];
    ai_exec_rule_action_t action;
    char                  justification[160];
} ai_exec_policy_rule_t;

typedef enum {
    AI_ENV_POLICY_CORE = 0, /* Inherit non-secret env vars; scrub secret-looking keys */
    AI_ENV_POLICY_ALL  = 1, /* Inherit all env vars except explicit exclude */
    AI_ENV_POLICY_NONE = 2  /* Minimal PATH/HOME/USER/LANG/TERM/TMPDIR + explicit include/set */
} ai_env_policy_mode_t;

#define AI_MAX_ENV_RULES 16
#define AI_MAX_HOOK_CMDS 8

typedef struct {
    char   pre_tool_use[AI_MAX_HOOK_CMDS][512];
    char   pre_tool_matchers[AI_MAX_HOOK_CMDS][128];
    size_t pre_tool_use_count;
    char   post_tool_use[AI_MAX_HOOK_CMDS][512];
    char   post_tool_matchers[AI_MAX_HOOK_CMDS][128];
    size_t post_tool_use_count;
    char   stop[AI_MAX_HOOK_CMDS][512];
    size_t stop_count;
    char   pre_compact[AI_MAX_HOOK_CMDS][512];
    size_t pre_compact_count;
    char   post_compact[AI_MAX_HOOK_CMDS][512];
    size_t post_compact_count;
    char   session_start[AI_MAX_HOOK_CMDS][512];
    size_t session_start_count;
    char   session_end[AI_MAX_HOOK_CMDS][512];
    size_t session_end_count;
    char   user_prompt_submit[AI_MAX_HOOK_CMDS][512];
    size_t user_prompt_submit_count;
    char   subagent_start[AI_MAX_HOOK_CMDS][512];
    char   subagent_start_matchers[AI_MAX_HOOK_CMDS][128];
    size_t subagent_start_count;
    char   subagent_stop[AI_MAX_HOOK_CMDS][512];
    char   subagent_stop_matchers[AI_MAX_HOOK_CMDS][128];
    size_t subagent_stop_count;
    char   permission_request[AI_MAX_HOOK_CMDS][512];
    char   permission_request_matchers[AI_MAX_HOOK_CMDS][128];
    size_t permission_request_count;
    char   notification[AI_MAX_HOOK_CMDS][512];
    char   notification_matchers[AI_MAX_HOOK_CMDS][128];
    size_t notification_count;
    char   elicitation[AI_MAX_HOOK_CMDS][512];
    char   elicitation_matchers[AI_MAX_HOOK_CMDS][128];
    size_t elicitation_count;
} ai_coding_hooks_t;

typedef struct {
    ai_env_policy_mode_t mode;
    char                 exclude[AI_MAX_ENV_RULES][64];
    size_t               exclude_count;
    char                 include[AI_MAX_ENV_RULES][64];
    size_t               include_count;
    char                 set_keys[AI_MAX_ENV_RULES][64];
    char                 set_vals[AI_MAX_ENV_RULES][256];
    size_t               set_count;
} ai_shell_env_policy_t;

typedef struct {
    pthread_mutex_t lock;
    bool            initialized;
    size_t          count;
    char            entries[AI_APPROVAL_CACHE_MAX][AI_APPROVAL_KEY_LEN];
} ai_approval_session_cache_t;

ai_sandbox_mode_t    ai_sandbox_mode_from_string(const char* str);
const char*          ai_sandbox_mode_to_string(ai_sandbox_mode_t mode);
ai_approval_policy_t ai_approval_policy_from_string(const char* str);
const char*          ai_approval_policy_to_string(ai_approval_policy_t policy);
ai_approval_decision_t ai_approval_decision_from_string(const char* str);
const char*            ai_approval_decision_to_string(ai_approval_decision_t decision);
ai_env_policy_mode_t   ai_env_policy_mode_from_string(const char* str);
const char*            ai_env_policy_mode_to_string(ai_env_policy_mode_t mode);

void ai_approval_session_cache_init(ai_approval_session_cache_t* cache);
bool ai_approval_session_cache_contains(ai_approval_session_cache_t* cache, const char* key);
void ai_approval_session_cache_add(ai_approval_session_cache_t* cache, const char* key);
void ai_approval_session_cache_clear(ai_approval_session_cache_t* cache);
void ai_approval_session_cache_free(ai_approval_session_cache_t* cache);

#ifdef __cplusplus
}
#endif
