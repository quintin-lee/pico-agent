#include "services/ai/coding/context/coding_git_webhook_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
opt_json_dup(const csilk_json_t* obj, const char* key, char** dst)
{
    free(*dst);
    *dst = NULL;
    const char* v = obj ? csilk_json_get_string(obj, key) : NULL;
    if (v && v[0]) {
        *dst = strdup(v);
    }
}

static void
parse_sender(coding_git_event_t* ev, const csilk_json_t* payload)
{
    const csilk_json_t* user = csilk_json_get_object(payload, "user");
    const char* username = user ? csilk_json_get_string(user, "username") : NULL;
    if (!username) {
        username = csilk_json_get_string(payload, "user_username");
    }
    coding_git_webhook_copy_str(ev->sender_username,
                                sizeof(ev->sender_username),
                                (username && username[0]) ? username : "unknown");
    const char* display = user ? csilk_json_get_string(user, "name") : NULL;
    if (!display) {
        display = csilk_json_get_string(payload, "user_name");
    }
    coding_git_webhook_copy_str(ev->sender_display_name, sizeof(ev->sender_display_name), display);
    const char* email = user ? csilk_json_get_string(user, "email") : NULL;
    if (!email) {
        email = csilk_json_get_string(payload, "user_email");
    }
    coding_git_webhook_copy_str(ev->sender_email, sizeof(ev->sender_email), email);
    const char* avatar = user ? csilk_json_get_string(user, "avatar_url") : NULL;
    if (!avatar) {
        avatar = csilk_json_get_string(payload, "user_avatar");
    }
    coding_git_webhook_copy_str(ev->sender_avatar_url, sizeof(ev->sender_avatar_url), avatar);
    coding_git_webhook_copy_str(ev->sender_user_type, sizeof(ev->sender_user_type), "User");
}

static void
set_repo(coding_git_event_t* ev, const csilk_json_t* payload)
{
    const csilk_json_t* project = csilk_json_get_object(payload, "project");
    const char* path = project ? csilk_json_get_string(project, "path_with_namespace") : NULL;
    if (!path) {
        const csilk_json_t* repository = csilk_json_get_object(payload, "repository");
        path = repository ? csilk_json_get_string(repository, "homepage") : NULL;
    }
    coding_git_webhook_copy_str(ev->repo_full_name, sizeof(ev->repo_full_name), path);
}

static bool
parse_merge_request(coding_git_event_t* ev, const csilk_json_t* payload, const char* action_default)
{
    const csilk_json_t* attrs = csilk_json_get_object(payload, "object_attributes");
    const char*         action = attrs ? csilk_json_get_string(attrs, "action") : NULL;
    if (!action) {
        action = action_default ? action_default : "open";
    }
    if (strcmp(action, "open") == 0 || strcmp(action, "reopen") == 0) {
        ev->event_kind = CODING_GIT_EVENT_PULL_REQUEST_OPENED;
    } else if (strcmp(action, "update") == 0) {
        ev->event_kind = CODING_GIT_EVENT_PULL_REQUEST_SYNCHRONIZE;
    } else {
        ev->event_kind = CODING_GIT_EVENT_UNKNOWN;
    }
    ev->is_pull_request = true;
    if (attrs) {
        int64_t iid = csilk_json_get_int(attrs, "iid");
        if (iid <= 0) {
            iid = csilk_json_get_int(attrs, "id");
        }
        if (iid > 0) {
            ev->has_issue_or_pr_number = true;
            ev->issue_or_pr_number = iid;
        }
        opt_json_dup(attrs, "title", &ev->title);
        opt_json_dup(attrs, "description", &ev->body_text);
        const csilk_json_t* lc = csilk_json_get_object(attrs, "last_commit");
        const char*         sha = lc ? csilk_json_get_string(lc, "id") : NULL;
        if (!sha) {
            sha = csilk_json_get_string(attrs, "sha");
        }
        coding_git_webhook_copy_str(ev->head_sha, sizeof(ev->head_sha), sha);
        coding_git_webhook_copy_json_str(ev->base_branch, sizeof(ev->base_branch), attrs, "target_branch");
        coding_git_webhook_copy_json_str(ev->head_branch, sizeof(ev->head_branch), attrs, "source_branch");
        coding_git_webhook_copy_json_str(ev->html_url, sizeof(ev->html_url), attrs, "url");
    }
    if (!ev->html_url[0] && ev->has_issue_or_pr_number) {
        coding_git_webhook_derive_html_url(CODING_GIT_PLATFORM_GITLAB,
                                           ev->repo_full_name,
                                           true,
                                           ev->issue_or_pr_number,
                                           ev->html_url,
                                           sizeof(ev->html_url));
    }
    return true;
}

static bool
parse_note(coding_git_event_t* ev, const csilk_json_t* payload)
{
    const csilk_json_t* attrs = csilk_json_get_object(payload, "object_attributes");
    const char* noteable = attrs ? csilk_json_get_string(attrs, "noteable_type") : NULL;
    bool is_pr = noteable && strcmp(noteable, "MergeRequest") == 0;
    ev->event_kind = CODING_GIT_EVENT_ISSUE_COMMENT_CREATED;
    ev->is_pull_request = is_pr;
    const csilk_json_t* target = csilk_json_get_object(payload, is_pr ? "merge_request" : "issue");
    if (target) {
        int64_t iid = csilk_json_get_int(target, "iid");
        if (iid > 0) {
            ev->has_issue_or_pr_number = true;
            ev->issue_or_pr_number = iid;
        }
        opt_json_dup(target, "title", &ev->title);
    }
    if (attrs) {
        int64_t cid = csilk_json_get_int(attrs, "id");
        if (cid >= 0) {
            ev->has_comment_id = true;
            ev->comment_id = cid;
        }
        opt_json_dup(attrs, "note", &ev->body_text);
        coding_git_webhook_copy_json_str(ev->html_url, sizeof(ev->html_url), attrs, "url");
    }
    if (!ev->html_url[0] && ev->has_issue_or_pr_number) {
        coding_git_webhook_derive_html_url(CODING_GIT_PLATFORM_GITLAB,
                                           ev->repo_full_name,
                                           is_pr,
                                           ev->issue_or_pr_number,
                                           ev->html_url,
                                           sizeof(ev->html_url));
    }
    return true;
}

static bool
parse_push(coding_git_event_t* ev, const csilk_json_t* payload)
{
    ev->event_kind = CODING_GIT_EVENT_PUSH;
    coding_git_webhook_copy_json_str(ev->head_sha, sizeof(ev->head_sha), payload, "after");
    const char* ref = csilk_json_get_string(payload, "ref");
    if (ref) {
        const char* prefix = "refs/heads/";
        if (strncmp(ref, prefix, strlen(prefix)) == 0) {
            ref += strlen(prefix);
        }
        coding_git_webhook_copy_str(ev->head_branch, sizeof(ev->head_branch), ref);
    }
    return true;
}

bool
coding_git_webhook_parse_gitlab(const csilk_json_t*                 payload,
                                const coding_git_webhook_headers_t* headers,
                                coding_git_event_t*                 out,
                                char*                               err_buf,
                                size_t                              err_cap)
{
    (void)err_buf;
    (void)err_cap;
    const char* event = headers ? headers->gitlab_event : NULL;
    if (!event) {
        event = "";
    }
    const char* object_kind = csilk_json_get_string(payload, "object_kind");
    if (!object_kind) {
        object_kind = "";
    }
    out->platform = CODING_GIT_PLATFORM_GITLAB;
    set_repo(out, payload);
    parse_sender(out, payload);

    if (strcmp(event, "Merge Request Hook") == 0 || strcmp(object_kind, "merge_request") == 0) {
        return parse_merge_request(out, payload, "open");
    }
    if (strcmp(event, "Note Hook") == 0 || strcmp(object_kind, "note") == 0) {
        return parse_note(out, payload);
    }
    if (strcmp(event, "Push Hook") == 0 || strcmp(object_kind, "push") == 0) {
        return parse_push(out, payload);
    }
    out->event_kind = CODING_GIT_EVENT_UNKNOWN;
    return true;
}
