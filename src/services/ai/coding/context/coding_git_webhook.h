#pragma once

#include "csilk/csilk.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CODING_GIT_PLATFORM_UNKNOWN = 0,
    CODING_GIT_PLATFORM_GITHUB,
    CODING_GIT_PLATFORM_GITLAB,
    CODING_GIT_PLATFORM_GITEE,
} coding_git_platform_t;

typedef enum {
    CODING_GIT_EVENT_UNKNOWN = 0,
    CODING_GIT_EVENT_PING,
    CODING_GIT_EVENT_PULL_REQUEST_OPENED,
    CODING_GIT_EVENT_PULL_REQUEST_SYNCHRONIZE,
    CODING_GIT_EVENT_ISSUE_COMMENT_CREATED,
    CODING_GIT_EVENT_PUSH,
} coding_git_event_kind_t;

typedef enum {
    CODING_GIT_WEBHOOK_ACCEPT = 0,
    CODING_GIT_WEBHOOK_IGNORE_DISABLED,
    CODING_GIT_WEBHOOK_IGNORE_BOT,
    CODING_GIT_WEBHOOK_IGNORE_COMMENT_DISABLED,
    CODING_GIT_WEBHOOK_IGNORE_TRIGGER_MISMATCH,
    CODING_GIT_WEBHOOK_IGNORE_PR_DISABLED,
    CODING_GIT_WEBHOOK_IGNORE_AUTO_REVIEW_DISABLED,
    CODING_GIT_WEBHOOK_IGNORE_NON_CODE_PR,
    CODING_GIT_WEBHOOK_IGNORE_EVENT_DISABLED,
    CODING_GIT_WEBHOOK_IGNORE_UNKNOWN,
} coding_git_webhook_decision_t;

typedef struct {
    const char* hub_signature_256;
    const char* github_event;
    const char* gitlab_token;
    const char* gitlab_event;
    const char* gitee_token;
    const char* gitee_event;
} coding_git_webhook_headers_t;

typedef struct {
    coding_git_platform_t    platform;
    coding_git_event_kind_t  event_kind;
    char                     repo_full_name[256];
    bool                     is_pull_request;
    bool                     has_issue_or_pr_number;
    int64_t                  issue_or_pr_number;
    char                     sender_username[128];
    char                     sender_display_name[128];
    char                     sender_email[128];
    char                     sender_user_type[32];
    char                     sender_avatar_url[512];
    char                     sender_author_association[64];
    bool                     has_commit_author;
    char                     commit_author_name[128];
    char                     commit_author_email[128];
    char*                    title;
    char*                    body_text;
    bool                     has_comment_id;
    int64_t                  comment_id;
    char                     head_sha[128];
    char                     base_branch[128];
    char                     head_branch[128];
    char                     html_url[512];
} coding_git_event_t;

typedef struct {
    char project_hash[128];
    bool enabled;
    bool last_enabled_state;
    char channel[32];
    char sync_mode[32];
    char repo_identifier[256];
    char access_token[512];
    char custom_api_base[512];
    char payload_url[512];
    char webhook_secret[512];
    int  polling_interval_seconds;
    bool polling_only_active_pr;
    bool event_pull_request;
    bool event_issue_comment;
    bool event_push;
    char trigger_keyword[512];
    bool auto_review_new_pr;
    bool update_existing_comment;
    char github_app_id[128];
    char github_app_private_key[2048];
    char github_app_private_key_path[512];
    bool has_github_app_private_key;
} coding_git_binding_config_t;

/** Verify webhook signature/token for the given platform. */
bool coding_git_webhook_verify(coding_git_platform_t          platform,
                               const char*                    secret,
                               const coding_git_webhook_headers_t* headers,
                               const char*                    body,
                               size_t                         body_len);

/** Parse a raw JSON payload using platform headers into a normalized event. */
bool coding_git_webhook_parse_event(coding_git_platform_t          platform,
                                    const coding_git_webhook_headers_t* headers,
                                    const csilk_json_t*            payload,
                                    coding_git_event_t*            out,
                                    char*                          err_buf,
                                    size_t                         err_cap);

void coding_git_event_free(coding_git_event_t* ev);

/** Trigger keyword matching (comma/pipe/newline separated, case-insensitive). */
bool coding_git_trigger_matches(const char* body, const char* raw_keywords);
bool coding_git_event_is_bot(const coding_git_event_t* ev);

/** Parse binding configuration JSON with snake/camel aliases and defaults. */
bool coding_git_binding_config_parse_json(const csilk_json_t*          payload,
                                          coding_git_binding_config_t* out,
                                          char*                        err_buf,
                                          size_t                       err_cap);

/**
 * Enforce the GitHub App-only automation policy. Returns true when the config
 * was forcibly disabled (enabled non-GitHub-App mode).
 */
bool coding_git_binding_config_sanitize(coding_git_binding_config_t* cfg);

/** Decide whether a normalized event should enqueue a review/automation task. */
coding_git_webhook_decision_t coding_git_webhook_should_trigger(
    const coding_git_binding_config_t* cfg,
    const coding_git_event_t*          ev,
    const char**                       reason_out);

#ifdef __cplusplus
}
#endif
