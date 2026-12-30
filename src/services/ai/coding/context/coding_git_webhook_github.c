#include "services/ai/coding/context/coding_git_webhook_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
set_sender_from_obj(coding_git_event_t* ev, const csilk_json_t* user, const char* default_type)
{
    if (!user) {
        coding_git_webhook_copy_str(ev->sender_user_type, sizeof(ev->sender_user_type),
                                    default_type ? default_type : "User");
        coding_git_webhook_copy_str(ev->sender_username, sizeof(ev->sender_username), "unknown");
        return;
    }
    coding_git_webhook_copy_json_str(ev->sender_username, sizeof(ev->sender_username), user, "login");
    if (!ev->sender_username[0]) {
        coding_git_webhook_copy_str(ev->sender_username, sizeof(ev->sender_username), "unknown");
    }
    coding_git_webhook_copy_json_str(ev->sender_display_name, sizeof(ev->sender_display_name), user, "name");
    coding_git_webhook_copy_json_str(ev->sender_email, sizeof(ev->sender_email), user, "email");
    coding_git_webhook_copy_json_str(ev->sender_avatar_url, sizeof(ev->sender_avatar_url), user, "avatar_url");
    const char* type = csilk_json_get_string(user, "type");
    coding_git_webhook_copy_str(ev->sender_user_type,
                                sizeof(ev->sender_user_type),
                                (type && type[0]) ? type : (default_type ? default_type : "User"));
    coding_git_webhook_copy_json_str(ev->sender_author_association,
                                     sizeof(ev->sender_author_association),
                                     user,
                                     "author_association");
}

static void
set_opt_json(const csilk_json_t* obj, const char* key, char** dst)
{
    free(*dst);
    *dst = NULL;
    const char* v = obj ? csilk_json_get_string(obj, key) : NULL;
    if (v && v[0]) {
        *dst = strdup(v);
    }
}

static bool
parse_pull_request(coding_git_event_t* ev, const csilk_json_t* payload)
{
    const char* action = csilk_json_get_string(payload, "action");
    if (!action) {
        action = "";
    }
    if (strcmp(action, "opened") == 0 || strcmp(action, "reopened") == 0) {
        ev->event_kind = CODING_GIT_EVENT_PULL_REQUEST_OPENED;
    } else if (strcmp(action, "synchronize") == 0) {
        ev->event_kind = CODING_GIT_EVENT_PULL_REQUEST_SYNCHRONIZE;
    } else {
        ev->event_kind = CODING_GIT_EVENT_UNKNOWN;
    }
    const csilk_json_t* pr = csilk_json_get_object(payload, "pull_request");
    ev->is_pull_request = true;
    int64_t number = csilk_json_get_int(payload, "number");
    if (number <= 0 && pr) {
        number = csilk_json_get_int(pr, "number");
    }
    if (number > 0) {
        ev->has_issue_or_pr_number = true;
        ev->issue_or_pr_number = number;
    }
    if (pr) {
        const csilk_json_t* head = csilk_json_get_object(pr, "head");
        const csilk_json_t* base = csilk_json_get_object(pr, "base");
        if (head) {
            coding_git_webhook_copy_json_str(ev->head_sha, sizeof(ev->head_sha), head, "sha");
            coding_git_webhook_copy_json_str(ev->head_branch, sizeof(ev->head_branch), head, "ref");
        }
        if (base) {
            coding_git_webhook_copy_json_str(ev->base_branch, sizeof(ev->base_branch), base, "ref");
        }
        set_opt_json(pr, "title", &ev->title);
        set_opt_json(pr, "body", &ev->body_text);
        coding_git_webhook_copy_json_str(ev->html_url, sizeof(ev->html_url), pr, "html_url");
    }
    return true;
}

static bool
parse_issue_comment(coding_git_event_t* ev, const csilk_json_t* payload)
{
    const char* action = csilk_json_get_string(payload, "action");
    if (!action || strcmp(action, "created") != 0) {
        ev->event_kind = CODING_GIT_EVENT_UNKNOWN;
        return true;
    }
    ev->event_kind = CODING_GIT_EVENT_ISSUE_COMMENT_CREATED;
    const csilk_json_t* issue = csilk_json_get_object(payload, "issue");
    const csilk_json_t* comment = csilk_json_get_object(payload, "comment");
    int64_t             number = issue ? csilk_json_get_int(issue, "number") : 0;
    if (number > 0) {
        ev->has_issue_or_pr_number = true;
        ev->issue_or_pr_number = number;
    }
    ev->is_pull_request = issue && csilk_json_get(issue, "pull_request") != NULL;
    if (issue) {
        set_opt_json(issue, "title", &ev->title);
        coding_git_webhook_copy_json_str(ev->html_url, sizeof(ev->html_url), issue, "html_url");
    }
    if (comment) {
        int64_t cid = csilk_json_get_int(comment, "id");
        if (cid >= 0) {
            ev->has_comment_id = true;
            ev->comment_id = cid;
        }
        set_opt_json(comment, "body", &ev->body_text);
        const char* curl = csilk_json_get_string(comment, "html_url");
        if (curl && curl[0]) {
            coding_git_webhook_copy_str(ev->html_url, sizeof(ev->html_url), curl);
        }
        const char* assoc = csilk_json_get_string(comment, "author_association");
        if (!assoc && issue) {
            assoc = csilk_json_get_string(issue, "author_association");
        }
        coding_git_webhook_copy_str(ev->sender_author_association,
                                    sizeof(ev->sender_author_association),
                                    assoc);
        const csilk_json_t* cuser = csilk_json_get_object(comment, "user");
        if (cuser) {
            set_sender_from_obj(ev, cuser, "User");
            /* Keep author association resolved from comment/issue. */
            coding_git_webhook_copy_str(ev->sender_author_association,
                                        sizeof(ev->sender_author_association),
                                        assoc);
        }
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
        coding_git_webhook_copy_str(ev->base_branch, sizeof(ev->base_branch), ref);
        coding_git_webhook_copy_str(ev->head_branch, sizeof(ev->head_branch), ref);
    }
    const csilk_json_t* pusher = csilk_json_get_object(payload, "pusher");
    if (pusher) {
        const char* name = csilk_json_get_string(pusher, "name");
        const char* email = csilk_json_get_string(pusher, "email");
        coding_git_webhook_copy_str(ev->sender_username, sizeof(ev->sender_username), name ? name : "");
        coding_git_webhook_copy_str(ev->sender_email, sizeof(ev->sender_email), email);
        coding_git_webhook_copy_str(ev->sender_user_type, sizeof(ev->sender_user_type), "User");
        coding_git_webhook_copy_str(ev->sender_author_association,
                                    sizeof(ev->sender_author_association),
                                    "COLLABORATOR");
        ev->has_commit_author = true;
        coding_git_webhook_copy_str(ev->commit_author_name,
                                    sizeof(ev->commit_author_name),
                                    name ? name : "");
        coding_git_webhook_copy_str(ev->commit_author_email,
                                    sizeof(ev->commit_author_email),
                                    email);
    }
    if (ev->sender_username[0] == '\0') {
        set_sender_from_obj(ev, csilk_json_get_object(payload, "sender"), "User");
    }
    return true;
}

bool
coding_git_webhook_parse_github(const csilk_json_t*                 payload,
                                const coding_git_webhook_headers_t* headers,
                                coding_git_event_t*                 out,
                                char*                               err_buf,
                                size_t                              err_cap)
{
    const char* event = headers ? headers->github_event : NULL;
    if (!event) {
        event = "";
    }
    while (*event == ' ' || *event == '\t') {
        event++;
    }
    size_t elen = strlen(event);
    while (elen > 0 && (event[elen - 1] == ' ' || event[elen - 1] == '\t')) {
        elen--;
    }
    if (elen == 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "Missing X-GitHub-Event header");
        }
        return false;
    }
    char event_type[64];
    size_t copy_len = elen < sizeof(event_type) - 1 ? elen : sizeof(event_type) - 1;
    memcpy(event_type, event, copy_len);
    event_type[copy_len] = '\0';

    out->platform = CODING_GIT_PLATFORM_GITHUB;
    const csilk_json_t* repo = csilk_json_get_object(payload, "repository");
    if (repo) {
        coding_git_webhook_copy_json_str(out->repo_full_name, sizeof(out->repo_full_name), repo, "full_name");
    }
    set_sender_from_obj(out, csilk_json_get_object(payload, "sender"), "User");

    if (strcmp(event_type, "ping") == 0) {
        out->event_kind = CODING_GIT_EVENT_PING;
        if (repo) {
            coding_git_webhook_copy_json_str(out->html_url, sizeof(out->html_url), repo, "html_url");
        }
        return true;
    }
    if (strcmp(event_type, "pull_request") == 0) {
        return parse_pull_request(out, payload);
    }
    if (strcmp(event_type, "issue_comment") == 0) {
        return parse_issue_comment(out, payload);
    }
    if (strcmp(event_type, "push") == 0) {
        return parse_push(out, payload);
    }
    out->event_kind = CODING_GIT_EVENT_UNKNOWN;
    return true;
}
