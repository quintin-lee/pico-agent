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
    const csilk_json_t* sender = csilk_json_get_object(payload, "sender");
    const csilk_json_t* user = csilk_json_get_object(payload, "user");
    const char*         login = sender ? csilk_json_get_string(sender, "login") : NULL;
    if (!login) {
        login = user ? csilk_json_get_string(user, "login") : NULL;
    }
    coding_git_webhook_copy_str(ev->sender_username,
                                sizeof(ev->sender_username),
                                (login && login[0]) ? login : "unknown");
    const char* name = sender ? csilk_json_get_string(sender, "name") : NULL;
    if (!name) {
        name = user ? csilk_json_get_string(user, "name") : NULL;
    }
    coding_git_webhook_copy_str(ev->sender_display_name, sizeof(ev->sender_display_name), name);
    const char* email = sender ? csilk_json_get_string(sender, "email") : NULL;
    if (!email) {
        email = user ? csilk_json_get_string(user, "email") : NULL;
    }
    coding_git_webhook_copy_str(ev->sender_email, sizeof(ev->sender_email), email);
    const char* avatar = sender ? csilk_json_get_string(sender, "avatar_url") : NULL;
    if (!avatar) {
        avatar = user ? csilk_json_get_string(user, "avatar_url") : NULL;
    }
    coding_git_webhook_copy_str(ev->sender_avatar_url, sizeof(ev->sender_avatar_url), avatar);
    coding_git_webhook_copy_str(ev->sender_user_type, sizeof(ev->sender_user_type), "User");
}

static void
set_repo(coding_git_event_t* ev, const csilk_json_t* payload)
{
    const csilk_json_t* repo = csilk_json_get_object(payload, "repository");
    const char* full = repo ? csilk_json_get_string(repo, "full_name") : NULL;
    if (!full) {
        full = repo ? csilk_json_get_string(repo, "path_with_namespace") : NULL;
    }
    coding_git_webhook_copy_str(ev->repo_full_name, sizeof(ev->repo_full_name), full);
}

static bool
parse_note(coding_git_event_t* ev, const csilk_json_t* payload)
{
    ev->event_kind = CODING_GIT_EVENT_ISSUE_COMMENT_CREATED;
    const csilk_json_t* pr = csilk_json_get_object(payload, "pull_request");
    const char*         noteable = csilk_json_get_string(payload, "noteable_type");
    bool                is_pr = pr != NULL || (noteable && strcmp(noteable, "PullRequest") == 0);
    ev->is_pull_request = is_pr;
    const csilk_json_t* target = csilk_json_get_object(payload, is_pr ? "pull_request" : "issue");
    if (target) {
        int64_t number = csilk_json_get_int(target, "number");
        if (number > 0) {
            ev->has_issue_or_pr_number = true;
            ev->issue_or_pr_number = number;
        }
        opt_json_dup(target, "title", &ev->title);
    }
    const csilk_json_t* comment = csilk_json_get_object(payload, "comment");
    if (comment) {
        int64_t cid = csilk_json_get_int(comment, "id");
        if (cid >= 0) {
            ev->has_comment_id = true;
            ev->comment_id = cid;
        }
        opt_json_dup(comment, "body", &ev->body_text);
        coding_git_webhook_copy_json_str(ev->html_url, sizeof(ev->html_url), comment, "html_url");
    }
    if (!ev->html_url[0] && ev->has_issue_or_pr_number) {
        coding_git_webhook_derive_html_url(CODING_GIT_PLATFORM_GITEE,
                                           ev->repo_full_name,
                                           is_pr,
                                           ev->issue_or_pr_number,
                                           ev->html_url,
                                           sizeof(ev->html_url));
    }
    return true;
}

static bool
parse_pr(coding_git_event_t* ev, const csilk_json_t* payload)
{
    const csilk_json_t* pr = csilk_json_get_object(payload, "pull_request");
    const char*         action = csilk_json_get_string(payload, "action");
    if (!action) {
        action = "open";
    }
    if (strcmp(action, "open") == 0 || strcmp(action, "reopen") == 0) {
        ev->event_kind = CODING_GIT_EVENT_PULL_REQUEST_OPENED;
    } else if (strcmp(action, "update") == 0 || strcmp(action, "synchronize") == 0) {
        ev->event_kind = CODING_GIT_EVENT_PULL_REQUEST_SYNCHRONIZE;
    } else {
        ev->event_kind = CODING_GIT_EVENT_UNKNOWN;
    }
    ev->is_pull_request = true;
    int64_t number = pr ? csilk_json_get_int(pr, "number") : 0;
    if (number <= 0) {
        number = csilk_json_get_int(payload, "number");
    }
    if (number > 0) {
        ev->has_issue_or_pr_number = true;
        ev->issue_or_pr_number = number;
    }
    if (pr) {
        opt_json_dup(pr, "title", &ev->title);
        opt_json_dup(pr, "body", &ev->body_text);
        const csilk_json_t* head = csilk_json_get_object(pr, "head");
        const csilk_json_t* base = csilk_json_get_object(pr, "base");
        if (head) {
            coding_git_webhook_copy_json_str(ev->head_sha, sizeof(ev->head_sha), head, "sha");
            coding_git_webhook_copy_json_str(ev->head_branch, sizeof(ev->head_branch), head, "ref");
        }
        if (base) {
            coding_git_webhook_copy_json_str(ev->base_branch, sizeof(ev->base_branch), base, "ref");
        }
        coding_git_webhook_copy_json_str(ev->html_url, sizeof(ev->html_url), pr, "html_url");
    }
    if (!ev->html_url[0] && ev->has_issue_or_pr_number) {
        coding_git_webhook_derive_html_url(CODING_GIT_PLATFORM_GITEE,
                                           ev->repo_full_name,
                                           true,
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
coding_git_webhook_parse_gitee(const csilk_json_t*                 payload,
                               const coding_git_webhook_headers_t* headers,
                               coding_git_event_t*                 out,
                               char*                               err_buf,
                               size_t                              err_cap)
{
    (void)err_buf;
    (void)err_cap;
    const char* event = headers ? headers->gitee_event : NULL;
    if (!event) {
        event = "";
    }
    out->platform = CODING_GIT_PLATFORM_GITEE;
    set_repo(out, payload);
    parse_sender(out, payload);

    if (strcmp(event, "Note Hook") == 0 || csilk_json_get(payload, "comment") != NULL) {
        return parse_note(out, payload);
    }
    if (strcmp(event, "Pull Request Hook") == 0 || strcmp(event, "Merge Request Hook") == 0 ||
        csilk_json_get(payload, "pull_request") != NULL) {
        return parse_pr(out, payload);
    }
    if (strcmp(event, "Push Hook") == 0) {
        return parse_push(out, payload);
    }
    out->event_kind = CODING_GIT_EVENT_UNKNOWN;
    return true;
}
