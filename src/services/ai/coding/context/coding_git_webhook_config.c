#include "services/ai/coding/context/coding_git_webhook_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char*
alias_string(const csilk_json_t* obj, const char* a, const char* b)
{
    if (!obj) {
        return NULL;
    }
    const char* v = csilk_json_get_string(obj, a);
    if (!v && b) {
        v = csilk_json_get_string(obj, b);
    }
    return v;
}

static void
copy_alias(char* dst, size_t cap, const csilk_json_t* obj, const char* a, const char* b)
{
    const char* v = alias_string(obj, a, b);
    if (v) {
        coding_git_webhook_copy_str(dst, cap, v);
    }
}

static bool
bool_alias(const csilk_json_t* obj, const char* a, const char* b, bool def)
{
    if (!obj) {
        return def;
    }
    const csilk_json_t* v = csilk_json_get(obj, a);
    if (!v && b) {
        v = csilk_json_get(obj, b);
    }
    return v ? csilk_json_as_bool(v, def) : def;
}

bool
coding_git_binding_config_parse_json(const csilk_json_t*          payload,
                                     coding_git_binding_config_t* out,
                                     char*                        err_buf,
                                     size_t                       err_cap)
{
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->polling_interval_seconds = 60;
    out->polling_only_active_pr = true;
    out->event_pull_request = true;
    out->event_issue_comment = true;
    out->event_push = false;
    out->auto_review_new_pr = true;
    out->update_existing_comment = true;
    coding_git_webhook_copy_str(out->sync_mode, sizeof(out->sync_mode), "webhook");
    coding_git_webhook_copy_str(out->trigger_keyword, sizeof(out->trigger_keyword), "@bot");
    if (!payload || !csilk_json_is_object(payload)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "binding config must be a JSON object");
        }
        return false;
    }
    copy_alias(out->project_hash, sizeof(out->project_hash), payload, "projectHash", "project_hash");
    if (out->project_hash[0] == '\0') {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "Missing project_hash in payload");
        }
        return false;
    }
    const csilk_json_t* enabled = csilk_json_get(payload, "enabled");
    out->enabled = enabled ? csilk_json_as_bool(enabled, false) : false;
    out->last_enabled_state = bool_alias(payload, "lastEnabledState", "last_enabled_state", false);
    copy_alias(out->channel, sizeof(out->channel), payload, "channel", NULL);
    copy_alias(out->sync_mode, sizeof(out->sync_mode), payload, "syncMode", "sync_mode");
    if (out->sync_mode[0] == '\0') {
        coding_git_webhook_copy_str(out->sync_mode, sizeof(out->sync_mode), "webhook");
    }
    copy_alias(out->repo_identifier, sizeof(out->repo_identifier), payload, "repoIdentifier", "repo_identifier");
    if (out->repo_identifier[0] == '\0') {
        copy_alias(out->repo_identifier, sizeof(out->repo_identifier), payload, "repoFullName", NULL);
    }
    const char* token = alias_string(payload, "accessToken", "access_token");
    if (!token) {
        token = csilk_json_get_string(payload, "githubPat");
    }
    if (token) {
        coding_git_webhook_copy_str(out->access_token, sizeof(out->access_token), token);
    }
    copy_alias(out->custom_api_base, sizeof(out->custom_api_base), payload, "customApiBase", "custom_api_base");

    const csilk_json_t* webhook = csilk_json_get_object(payload, "webhook");
    if (webhook) {
        copy_alias(out->payload_url, sizeof(out->payload_url), webhook, "payloadUrl", "payload_url");
        copy_alias(out->webhook_secret, sizeof(out->webhook_secret), webhook, "secret", NULL);
    }
    const csilk_json_t* polling = csilk_json_get_object(payload, "polling");
    if (polling) {
        int64_t interval = csilk_json_get_int(polling, "intervalSeconds");
        if (interval <= 0) {
            interval = csilk_json_get_int(polling, "interval_seconds");
        }
        if (interval > 0) {
            out->polling_interval_seconds = (int)interval;
        }
        out->polling_only_active_pr = bool_alias(
            polling, "onlyActivePr", "only_active_pr", true);
    }
    const csilk_json_t* events = csilk_json_get_object(payload, "events");
    if (events) {
        out->event_pull_request =
            bool_alias(events, "pullRequest", "pull_request", true);
        out->event_issue_comment =
            bool_alias(events, "issueComment", "issue_comment", true);
        out->event_push = bool_alias(events, "push", NULL, false);
    }
    const char* kw = alias_string(payload, "triggerKeyword", "trigger_keyword");
    if (kw) {
        coding_git_webhook_copy_str(out->trigger_keyword, sizeof(out->trigger_keyword), kw);
    }
    out->auto_review_new_pr = bool_alias(payload, "autoReviewNewPr", "auto_review_new_pr", true);
    out->update_existing_comment =
        bool_alias(payload, "updateExistingComment", "update_existing_comment", true);

    copy_alias(out->github_app_id, sizeof(out->github_app_id), payload, "githubAppId", "github_app_id");
    copy_alias(out->github_app_private_key,
               sizeof(out->github_app_private_key),
               payload,
               "githubAppPrivateKey",
               "github_app_private_key");
    copy_alias(out->github_app_private_key_path,
               sizeof(out->github_app_private_key_path),
               payload,
               "githubAppPrivateKeyPath",
               "github_app_private_key_path");
    bool has_key_content = false;
    for (const char* p = out->github_app_private_key; *p; p++) {
        if (!isspace((unsigned char)*p)) {
            has_key_content = true;
            break;
        }
    }
    bool has_key_path = false;
    for (const char* p = out->github_app_private_key_path; *p; p++) {
        if (!isspace((unsigned char)*p)) {
            has_key_path = true;
            break;
        }
    }
    out->has_github_app_private_key = has_key_content || has_key_path;
    return true;
}

bool
coding_git_binding_config_sanitize(coding_git_binding_config_t* cfg)
{
    if (!cfg) {
        return false;
    }
    char channel[32];
    coding_git_webhook_copy_str(channel, sizeof(channel), cfg->channel);
    for (char* p = channel; *p; p++) {
        *p = (char)tolower((unsigned char)*p);
    }
    bool is_github = strcmp(channel, "github") == 0;
    bool has_id = false;
    for (const char* p = cfg->github_app_id; *p; p++) {
        if (!isspace((unsigned char)*p)) {
            has_id = true;
            break;
        }
    }
    bool app_mode = is_github && has_id && cfg->has_github_app_private_key;
    if (cfg->enabled && !app_mode) {
        cfg->enabled = false;
        cfg->last_enabled_state = false;
        return true;
    }
    return false;
}

bool
coding_git_webhook_parse_event(coding_git_platform_t               platform,
                               const coding_git_webhook_headers_t* headers,
                               const csilk_json_t*                 payload,
                               coding_git_event_t*                 out,
                               char*                               err_buf,
                               size_t                              err_cap)
{
    if (!out || !payload) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "missing payload");
        }
        return false;
    }
    memset(out, 0, sizeof(*out));
    bool ok = false;
    switch (platform) {
    case CODING_GIT_PLATFORM_GITHUB:
        ok = coding_git_webhook_parse_github(payload, headers, out, err_buf, err_cap);
        break;
    case CODING_GIT_PLATFORM_GITLAB:
        ok = coding_git_webhook_parse_gitlab(payload, headers, out, err_buf, err_cap);
        break;
    case CODING_GIT_PLATFORM_GITEE:
        ok = coding_git_webhook_parse_gitee(payload, headers, out, err_buf, err_cap);
        break;
    default:
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "unsupported git platform");
        }
        return false;
    }
    if (!ok) {
        coding_git_event_free(out);
    }
    return ok;
}

static const char*
decision_reason(coding_git_webhook_decision_t d)
{
    switch (d) {
    case CODING_GIT_WEBHOOK_ACCEPT:
        return "accepted";
    case CODING_GIT_WEBHOOK_IGNORE_DISABLED:
        return "automation disabled";
    case CODING_GIT_WEBHOOK_IGNORE_BOT:
        return "ignoring self bot message";
    case CODING_GIT_WEBHOOK_IGNORE_COMMENT_DISABLED:
        return "issue comment dialogue is disabled by project config";
    case CODING_GIT_WEBHOOK_IGNORE_TRIGGER_MISMATCH:
        return "comment does not contain trigger keyword";
    case CODING_GIT_WEBHOOK_IGNORE_PR_DISABLED:
        return "pull request review is disabled by project config";
    case CODING_GIT_WEBHOOK_IGNORE_AUTO_REVIEW_DISABLED:
        return "auto review on new PR is disabled";
    case CODING_GIT_WEBHOOK_IGNORE_NON_CODE_PR:
        return "non-code PR event ignored";
    case CODING_GIT_WEBHOOK_IGNORE_EVENT_DISABLED:
        return "event type is disabled by project config";
    case CODING_GIT_WEBHOOK_IGNORE_UNKNOWN:
    default:
        return "event ignored or unhandled";
    }
}

coding_git_webhook_decision_t
coding_git_webhook_should_trigger(const coding_git_binding_config_t* cfg,
                                  const coding_git_event_t*          ev,
                                  const char**                       reason_out)
{
    coding_git_webhook_decision_t decision = CODING_GIT_WEBHOOK_ACCEPT;
    if (!cfg || !ev) {
        decision = CODING_GIT_WEBHOOK_IGNORE_UNKNOWN;
        goto done;
    }
    if (!cfg->enabled) {
        decision = CODING_GIT_WEBHOOK_IGNORE_DISABLED;
        goto done;
    }
    if (ev->event_kind == CODING_GIT_EVENT_PING) {
        decision = CODING_GIT_WEBHOOK_ACCEPT;
        goto done;
    }
    if (coding_git_event_is_bot(ev)) {
        decision = CODING_GIT_WEBHOOK_IGNORE_BOT;
        goto done;
    }
    if (ev->event_kind == CODING_GIT_EVENT_PUSH) {
        decision = cfg->event_push ? CODING_GIT_WEBHOOK_ACCEPT
                                   : CODING_GIT_WEBHOOK_IGNORE_EVENT_DISABLED;
        goto done;
    }
    if (ev->event_kind == CODING_GIT_EVENT_ISSUE_COMMENT_CREATED) {
        if (!cfg->event_issue_comment) {
            decision = CODING_GIT_WEBHOOK_IGNORE_COMMENT_DISABLED;
            goto done;
        }
        if (!coding_git_trigger_matches(ev->body_text ? ev->body_text : "",
                                        cfg->trigger_keyword)) {
            decision = CODING_GIT_WEBHOOK_IGNORE_TRIGGER_MISMATCH;
        }
        goto done;
    }
    if (ev->is_pull_request) {
        if (!cfg->event_pull_request) {
            decision = CODING_GIT_WEBHOOK_IGNORE_PR_DISABLED;
            goto done;
        }
        if (ev->event_kind == CODING_GIT_EVENT_PULL_REQUEST_OPENED) {
            if (!cfg->auto_review_new_pr) {
                decision = CODING_GIT_WEBHOOK_IGNORE_AUTO_REVIEW_DISABLED;
            }
            goto done;
        }
        if (ev->event_kind == CODING_GIT_EVENT_PULL_REQUEST_SYNCHRONIZE) {
            decision = CODING_GIT_WEBHOOK_ACCEPT;
            goto done;
        }
        decision = CODING_GIT_WEBHOOK_IGNORE_NON_CODE_PR;
        goto done;
    }
    if (ev->event_kind == CODING_GIT_EVENT_UNKNOWN) {
        decision = CODING_GIT_WEBHOOK_IGNORE_UNKNOWN;
    }
done:
    if (reason_out) {
        *reason_out = decision_reason(decision);
    }
    return decision;
}
