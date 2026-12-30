/**
 * @file test_ai_git_webhook_units.c
 * @brief Unit tests for git webhook signature verification, multi-platform
 *        payload normalization, trigger keyword matching and binding config.
 */
#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_git_webhook.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static csilk_json_t*
parse_json(const char* text)
{
    csilk_json_t* j = csilk_json_parse(text);
    assert(j != NULL);
    return j;
}

static void
test_signatures(void)
{
    coding_git_webhook_headers_t h;
    memset(&h, 0, sizeof(h));

    /* Empty/whitespace secret allows through for all platforms. */
    assert(coding_git_webhook_verify(
        CODING_GIT_PLATFORM_GITHUB, "", &h, "{}", 2));
    assert(coding_git_webhook_verify(
        CODING_GIT_PLATFORM_GITLAB, "   ", &h, "{}", 2));

    /* GitHub RFC 4231 test vector 2. */
    const char* gh_secret = "Jefe";
    const char* gh_body = "what do ya want for nothing?";
    uint8_t     mac[32];
    csilk_hmac_sha256((const uint8_t*)gh_secret,
                      strlen(gh_secret),
                      (const uint8_t*)gh_body,
                      strlen(gh_body),
                      mac);
    char sig_hex[80];
    snprintf(sig_hex,
             sizeof(sig_hex),
             "sha256=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x"
             "%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], mac[6], mac[7],
             mac[8], mac[9], mac[10], mac[11], mac[12], mac[13], mac[14], mac[15],
             mac[16], mac[17], mac[18], mac[19], mac[20], mac[21], mac[22], mac[23],
             mac[24], mac[25], mac[26], mac[27], mac[28], mac[29], mac[30], mac[31]);
    h.hub_signature_256 = sig_hex;
    assert(coding_git_webhook_verify(
        CODING_GIT_PLATFORM_GITHUB, gh_secret, &h, gh_body, strlen(gh_body)));
    /* Uppercase prefix/hex and surrounding whitespace accepted. */
    char upper[128];
    snprintf(upper, sizeof(upper), "  SHA256=%s  ", sig_hex + 7);
    for (char* p = upper + 9; *p; p++) {
        if (*p >= 'a' && *p <= 'f') {
            *p = (char)(*p - 'a' + 'A');
        }
    }
    h.hub_signature_256 = upper;
    assert(coding_git_webhook_verify(
        CODING_GIT_PLATFORM_GITHUB, gh_secret, &h, gh_body, strlen(gh_body)));
    h.hub_signature_256 = "sha256:deadbeef";
    assert(!coding_git_webhook_verify(
        CODING_GIT_PLATFORM_GITHUB, gh_secret, &h, gh_body, strlen(gh_body)));
    h.hub_signature_256 = NULL;
    assert(!coding_git_webhook_verify(
        CODING_GIT_PLATFORM_GITHUB, gh_secret, &h, gh_body, strlen(gh_body)));
    assert(!coding_git_webhook_verify(
        CODING_GIT_PLATFORM_GITHUB, "other", &h, gh_body, strlen(gh_body)));

    /* GitLab token. */
    h.gitlab_token = "  gl-token  ";
    assert(coding_git_webhook_verify(
        CODING_GIT_PLATFORM_GITLAB, "gl-token", &h, "{}", 2));
    assert(!coding_git_webhook_verify(
        CODING_GIT_PLATFORM_GITLAB, "wrong", &h, "{}", 2));
    h.gitlab_token = NULL;
    assert(!coding_git_webhook_verify(
        CODING_GIT_PLATFORM_GITLAB, "gl-token", &h, "{}", 2));

    /* Gitee token. */
    h.gitee_token = "gitee-secret";
    assert(coding_git_webhook_verify(
        CODING_GIT_PLATFORM_GITEE, "gitee-secret", &h, "{}", 2));
    assert(!coding_git_webhook_verify(
        CODING_GIT_PLATFORM_GITEE, "gitee-other", &h, "{}", 2));

    printf("[PASS] webhook signatures (github hmac, gitlab/gitee token)\n");
}

static void
test_github_parse(void)
{
    coding_git_webhook_headers_t h;
    memset(&h, 0, sizeof(h));
    coding_git_event_t ev;

    /* Missing event header is an error. */
    csilk_json_t* payload = parse_json("{\"repository\":{\"full_name\":\"acme/app\"}}");
    char err[128] = {0};
    assert(!coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITHUB, &h, payload, &ev, err, sizeof(err)));
    assert(strstr(err, "X-GitHub-Event") != NULL);
    csilk_json_free(payload);

    /* Pull request opened. */
    h.github_event = "pull_request";
    payload = parse_json(
        "{\"action\":\"opened\",\"number\":12,"
        "\"repository\":{\"full_name\":\"acme/app\"},"
        "\"pull_request\":{\"title\":\"Fix crash\",\"body\":\"Details\","
        "\"html_url\":\"https://github.com/acme/app/pull/12\","
        "\"head\":{\"sha\":\"abc123\",\"ref\":\"fix-crash\"},"
        "\"base\":{\"ref\":\"main\"}},"
        "\"sender\":{\"login\":\"alice\",\"name\":\"Alice\",\"email\":\"a@x\","
        "\"type\":\"User\",\"avatar_url\":\"https://a/av\","
        "\"author_association\":\"MEMBER\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITHUB, &h, payload, &ev, err, sizeof(err)));
    assert(ev.platform == CODING_GIT_PLATFORM_GITHUB);
    assert(ev.event_kind == CODING_GIT_EVENT_PULL_REQUEST_OPENED);
    assert(strcmp(ev.repo_full_name, "acme/app") == 0);
    assert(ev.is_pull_request && ev.has_issue_or_pr_number && ev.issue_or_pr_number == 12);
    assert(strcmp(ev.title, "Fix crash") == 0 && strcmp(ev.body_text, "Details") == 0);
    assert(strcmp(ev.head_sha, "abc123") == 0);
    assert(strcmp(ev.base_branch, "main") == 0 && strcmp(ev.head_branch, "fix-crash") == 0);
    assert(strcmp(ev.sender_username, "alice") == 0);
    assert(strcmp(ev.sender_user_type, "User") == 0);
    assert(strcmp(ev.sender_author_association, "MEMBER") == 0);
    assert(!coding_git_event_is_bot(&ev));
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    /* PR synchronize. */
    h.github_event = "pull_request";
    payload = parse_json(
        "{\"action\":\"synchronize\",\"number\":12,"
        "\"repository\":{\"full_name\":\"acme/app\"},"
        "\"pull_request\":{\"title\":\"Fix\",\"head\":{\"sha\":\"def456\"}},"
        "\"sender\":{\"login\":\"alice\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITHUB, &h, payload, &ev, err, sizeof(err)));
    assert(ev.event_kind == CODING_GIT_EVENT_PULL_REQUEST_SYNCHRONIZE);
    assert(strcmp(ev.sender_user_type, "User") == 0);
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    /* PR labeled is unknown/non-code. */
    h.github_event = "pull_request";
    payload = parse_json("{\"action\":\"labeled\",\"number\":1,"
                         "\"repository\":{\"full_name\":\"acme/app\"},"
                         "\"pull_request\":{},\"sender\":{\"login\":\"a\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITHUB, &h, payload, &ev, err, sizeof(err)));
    assert(ev.event_kind == CODING_GIT_EVENT_UNKNOWN);
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    /* Issue comment on a PR, with bot sender. */
    h.github_event = "issue_comment";
    payload = parse_json(
        "{\"action\":\"created\",\"repository\":{\"full_name\":\"acme/app\"},"
        "\"issue\":{\"number\":12,\"title\":\"Fix crash\",\"pull_request\":{\"url\":\"u\"},"
        "\"author_association\":\"CONTRIBUTOR\"},"
        "\"comment\":{\"id\":9001,\"body\":\"@bot review please\","
        "\"html_url\":\"https://github.com/acme/app/pull/12#issuecomment-9001\","
        "\"user\":{\"login\":\"dependabot[bot]\",\"type\":\"Bot\"}},"
        "\"sender\":{\"login\":\"dependabot[bot]\",\"type\":\"Bot\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITHUB, &h, payload, &ev, err, sizeof(err)));
    assert(ev.event_kind == CODING_GIT_EVENT_ISSUE_COMMENT_CREATED);
    assert(ev.is_pull_request && ev.has_issue_or_pr_number && ev.issue_or_pr_number == 12);
    assert(ev.has_comment_id && ev.comment_id == 9001);
    assert(strcmp(ev.body_text, "@bot review please") == 0);
    assert(strcmp(ev.sender_username, "dependabot[bot]") == 0);
    assert(strcmp(ev.sender_author_association, "CONTRIBUTOR") == 0);
    assert(coding_git_event_is_bot(&ev));
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    /* Issue comment not created is ignored (unknown). */
    payload = parse_json("{\"action\":\"edited\",\"repository\":{\"full_name\":\"acme/app\"},"
                         "\"issue\":{\"number\":3},\"comment\":{\"id\":1,\"body\":\"x\"},"
                         "\"sender\":{\"login\":\"a\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITHUB, &h, payload, &ev, err, sizeof(err)));
    assert(ev.event_kind == CODING_GIT_EVENT_UNKNOWN);
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    /* Push event. */
    h.github_event = "push";
    payload = parse_json(
        "{\"ref\":\"refs/heads/main\",\"after\":\"deadbeef\","
        "\"repository\":{\"full_name\":\"acme/app\"},"
        "\"pusher\":{\"name\":\"bob\",\"email\":\"bob@x\"},"
        "\"sender\":{\"login\":\"bob\",\"type\":\"User\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITHUB, &h, payload, &ev, err, sizeof(err)));
    assert(ev.event_kind == CODING_GIT_EVENT_PUSH);
    assert(!ev.is_pull_request);
    assert(strcmp(ev.head_sha, "deadbeef") == 0);
    assert(strcmp(ev.head_branch, "main") == 0);
    assert(ev.has_commit_author && strcmp(ev.commit_author_name, "bob") == 0);
    assert(strcmp(ev.commit_author_email, "bob@x") == 0);
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    /* Ping event. */
    h.github_event = "ping";
    payload = parse_json("{\"repository\":{\"full_name\":\"acme/app\","
                         "\"html_url\":\"https://github.com/acme/app\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITHUB, &h, payload, &ev, err, sizeof(err)));
    assert(ev.event_kind == CODING_GIT_EVENT_PING);
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    printf("[PASS] github webhook event parsing\n");
}

static void
test_gitlab_parse(void)
{
    coding_git_webhook_headers_t h;
    memset(&h, 0, sizeof(h));
    coding_git_event_t ev;
    char err[128] = {0};

    /* Merge request hook. */
    h.gitlab_event = "Merge Request Hook";
    csilk_json_t* payload = parse_json(
        "{\"object_kind\":\"merge_request\","
        "\"project\":{\"path_with_namespace\":\"grp/sub/app\"},"
        "\"user\":{\"username\":\"carol\",\"name\":\"Carol\",\"email\":\"c@x\","
        "\"avatar_url\":\"https://av\"},"
        "\"object_attributes\":{\"iid\":7,\"title\":\"Add feature\","
        "\"description\":\"Body text\",\"action\":\"open\","
        "\"last_commit\":{\"id\":\"sha111\"},\"target_branch\":\"main\","
        "\"source_branch\":\"feature/x\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITLAB, &h, payload, &ev, err, sizeof(err)));
    assert(ev.platform == CODING_GIT_PLATFORM_GITLAB);
    assert(ev.event_kind == CODING_GIT_EVENT_PULL_REQUEST_OPENED);
    assert(strcmp(ev.repo_full_name, "grp/sub/app") == 0);
    assert(ev.is_pull_request && ev.issue_or_pr_number == 7);
    assert(strcmp(ev.head_sha, "sha111") == 0);
    assert(strcmp(ev.title, "Add feature") == 0 && strcmp(ev.body_text, "Body text") == 0);
    assert(strcmp(ev.sender_username, "carol") == 0);
    /* html_url derived for GitLab MR. */
    assert(strcmp(ev.html_url, "https://gitlab.com/grp/sub/app/-/merge_requests/7") == 0);
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    /* Update action -> synchronize, flat user fields, repository homepage fallback. */
    payload = parse_json(
        "{\"object_kind\":\"merge_request\","
        "\"repository\":{\"homepage\":\"grp/fallback\"},"
        "\"user_username\":\"dave\",\"user_name\":\"Dave\","
        "\"object_attributes\":{\"id\":99,\"action\":\"update\","
        "\"last_commit\":{\"id\":\"sha222\"}}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITLAB, &h, payload, &ev, err, sizeof(err)));
    assert(ev.event_kind == CODING_GIT_EVENT_PULL_REQUEST_SYNCHRONIZE);
    assert(strcmp(ev.repo_full_name, "grp/fallback") == 0);
    assert(ev.issue_or_pr_number == 99);
    assert(strcmp(ev.sender_username, "dave") == 0);
    assert(strcmp(ev.sender_display_name, "Dave") == 0);
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    /* Note hook on merge request. */
    h.gitlab_event = "Note Hook";
    payload = parse_json(
        "{\"object_kind\":\"note\","
        "\"project\":{\"path_with_namespace\":\"grp/app\"},"
        "\"user\":{\"username\":\"erin\"},"
        "\"merge_request\":{\"iid\":5,\"title\":\"MR title\"},"
        "\"object_attributes\":{\"noteable_type\":\"MergeRequest\",\"id\":777,"
        "\"note\":\"@bot please review\",\"url\":\"https://gitlab.com/note/777\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITLAB, &h, payload, &ev, err, sizeof(err)));
    assert(ev.event_kind == CODING_GIT_EVENT_ISSUE_COMMENT_CREATED);
    assert(ev.is_pull_request && ev.issue_or_pr_number == 5);
    assert(ev.comment_id == 777);
    assert(strcmp(ev.body_text, "@bot please review") == 0);
    assert(strcmp(ev.title, "MR title") == 0);
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    /* Push hook. */
    h.gitlab_event = "Push Hook";
    payload = parse_json(
        "{\"object_kind\":\"push\",\"after\":\"sha333\",\"ref\":\"refs/heads/main\","
        "\"project\":{\"path_with_namespace\":\"grp/app\"},"
        "\"user\":{\"username\":\"frank\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITLAB, &h, payload, &ev, err, sizeof(err)));
    assert(ev.event_kind == CODING_GIT_EVENT_PUSH);
    assert(strcmp(ev.head_branch, "main") == 0);
    assert(strcmp(ev.head_sha, "sha333") == 0);
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    printf("[PASS] gitlab webhook event parsing\n");
}

static void
test_gitee_parse(void)
{
    coding_git_webhook_headers_t h;
    memset(&h, 0, sizeof(h));
    coding_git_event_t ev;
    char err[128] = {0};

    /* Note hook takes priority over pull_request present. */
    h.gitee_event = "Note Hook";
    csilk_json_t* payload = parse_json(
        "{\"repository\":{\"full_name\":\"owner/repo\"},"
        "\"sender\":{\"login\":\"grace\",\"name\":\"Grace\"},"
        "\"pull_request\":{\"number\":8,\"title\":\"PR title\"},"
        "\"comment\":{\"id\":55,\"body\":\"@bot hi\","
        "\"html_url\":\"https://gitee.com/owner/repo/pulls/8#note\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITEE, &h, payload, &ev, err, sizeof(err)));
    assert(ev.platform == CODING_GIT_PLATFORM_GITEE);
    assert(ev.event_kind == CODING_GIT_EVENT_ISSUE_COMMENT_CREATED);
    assert(ev.is_pull_request && ev.issue_or_pr_number == 8);
    assert(ev.comment_id == 55 && strcmp(ev.body_text, "@bot hi") == 0);
    assert(strcmp(ev.sender_username, "grace") == 0);
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    /* PR open with repository.path_with_namespace fallback. */
    h.gitee_event = "Pull Request Hook";
    payload = parse_json(
        "{\"action\":\"open\",\"repository\":{\"path_with_namespace\":\"o/r\"},"
        "\"pull_request\":{\"number\":3,\"title\":\"T\",\"body\":\"B\","
        "\"head\":{\"sha\":\"gsha\",\"ref\":\"feat\"},\"base\":{\"ref\":\"master\"}},"
        "\"sender\":{\"login\":\"henry\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITEE, &h, payload, &ev, err, sizeof(err)));
    assert(ev.event_kind == CODING_GIT_EVENT_PULL_REQUEST_OPENED);
    assert(strcmp(ev.repo_full_name, "o/r") == 0);
    assert(strcmp(ev.head_sha, "gsha") == 0);
    assert(strcmp(ev.html_url, "https://gitee.com/o/r/pulls/3") == 0);
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    /* PR update -> synchronize. */
    h.gitee_event = "Merge Request Hook";
    payload = parse_json(
        "{\"action\":\"update\",\"repository\":{\"full_name\":\"o/r\"},"
        "\"pull_request\":{\"number\":4,\"head\":{\"sha\":\"gsha2\"}},"
        "\"sender\":{\"login\":\"henry\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITEE, &h, payload, &ev, err, sizeof(err)));
    assert(ev.event_kind == CODING_GIT_EVENT_PULL_REQUEST_SYNCHRONIZE);
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    /* Push hook. */
    h.gitee_event = "Push Hook";
    payload = parse_json(
        "{\"after\":\"gpush\",\"ref\":\"refs/heads/dev\","
        "\"repository\":{\"full_name\":\"o/r\"},\"sender\":{\"login\":\"henry\"}}");
    assert(coding_git_webhook_parse_event(
        CODING_GIT_PLATFORM_GITEE, &h, payload, &ev, err, sizeof(err)));
    assert(ev.event_kind == CODING_GIT_EVENT_PUSH);
    assert(strcmp(ev.head_branch, "dev") == 0);
    coding_git_event_free(&ev);
    csilk_json_free(payload);

    printf("[PASS] gitee webhook event parsing\n");
}

static void
test_trigger_keywords_and_bot(void)
{
    assert(coding_git_trigger_matches("anything", ""));
    assert(coding_git_trigger_matches("anything", "   "));
    assert(coding_git_trigger_matches("hey @BOT review", "@bot"));
    assert(coding_git_trigger_matches("请 /review 一下", "@bot, /REVIEW | 其他"));
    assert(coding_git_trigger_matches("请 审查 一下", "，审查，"));
    assert(!coding_git_trigger_matches("plain comment", "@bot, /review"));
    assert(coding_git_trigger_matches("line1\nfoo", "foo\nbar"));

    coding_git_event_t ev;
    memset(&ev, 0, sizeof(ev));
    snprintf(ev.sender_username, sizeof(ev.sender_username), "somebot[bot]");
    assert(coding_git_event_is_bot(&ev));
    memset(&ev, 0, sizeof(ev));
    snprintf(ev.sender_username, sizeof(ev.sender_username), "alice");
    snprintf(ev.sender_user_type, sizeof(ev.sender_user_type), "Bot");
    assert(coding_git_event_is_bot(&ev));
    memset(&ev, 0, sizeof(ev));
    snprintf(ev.sender_username, sizeof(ev.sender_username), "alice");
    assert(!coding_git_event_is_bot(&ev));

    printf("[PASS] trigger keyword and bot filtering\n");
}

static void
test_binding_config_and_decisions(void)
{
    /* Defaults: enabled disabled, events default PR/comment on, trigger @bot. */
    csilk_json_t* j = parse_json("{\"projectHash\":\"proj123\",\"channel\":\"github\"}");
    coding_git_binding_config_t cfg;
    char err[128] = {0};
    assert(coding_git_binding_config_parse_json(j, &cfg, err, sizeof(err)));
    assert(strcmp(cfg.project_hash, "proj123") == 0);
    assert(!cfg.enabled);
    assert(strcmp(cfg.trigger_keyword, "@bot") == 0);
    assert(cfg.event_pull_request && cfg.event_issue_comment && !cfg.event_push);
    assert(cfg.auto_review_new_pr && cfg.update_existing_comment);
    assert(!cfg.has_github_app_private_key);
    csilk_json_free(j);

    /* Enabling without GitHub App credentials is force-disabled. */
    j = parse_json(
        "{\"project_hash\":\"p1\",\"enabled\":true,\"last_enabled_state\":true,"
        "\"channel\":\"github\",\"webhook\":{\"secret\":\"s3cret\","
        "\"payload_url\":\"https://host/api/webhooks/git\"},"
        "\"events\":{\"pull_request\":true,\"issue_comment\":false,\"push\":true},"
        "\"trigger_keyword\":\"/review, @bot\","
        "\"auto_review_new_pr\":false,\"githubPat\":\"ghp_pat\"}");
    assert(coding_git_binding_config_parse_json(j, &cfg, err, sizeof(err)));
    assert(strcmp(cfg.webhook_secret, "s3cret") == 0);
    assert(strcmp(cfg.payload_url, "https://host/api/webhooks/git") == 0);
    assert(!cfg.event_issue_comment && cfg.event_push);
    assert(!cfg.auto_review_new_pr);
    assert(strcmp(cfg.trigger_keyword, "/review, @bot") == 0);
    assert(strcmp(cfg.access_token, "ghp_pat") == 0);
    assert(coding_git_binding_config_sanitize(&cfg));
    assert(!cfg.enabled && !cfg.last_enabled_state);
    csilk_json_free(j);

    /* GitHub App mode permits enabled. */
    j = parse_json(
        "{\"project_hash\":\"p2\",\"enabled\":true,\"channel\":\"github\","
        "\"github_app_id\":\"12345\","
        "\"github_app_private_key_path\":\"/keys/app.pem\","
        "\"webhook\":{\"secret\":\"k\"}}");
    assert(coding_git_binding_config_parse_json(j, &cfg, err, sizeof(err)));
    assert(cfg.enabled && cfg.has_github_app_private_key);
    assert(!coding_git_binding_config_sanitize(&cfg));
    assert(cfg.enabled);
    csilk_json_free(j);

    /* Trigger decisions. */
    cfg.enabled = true;
    cfg.event_pull_request = true;
    cfg.event_issue_comment = true;
    cfg.auto_review_new_pr = true;
    snprintf(cfg.trigger_keyword, sizeof(cfg.trigger_keyword), "@bot");

    coding_git_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.platform = CODING_GIT_PLATFORM_GITHUB;
    ev.event_kind = CODING_GIT_EVENT_PULL_REQUEST_OPENED;
    ev.is_pull_request = true;
    snprintf(ev.repo_full_name, sizeof(ev.repo_full_name), "acme/app");
    ev.issue_or_pr_number = 1;
    ev.has_issue_or_pr_number = true;
    snprintf(ev.sender_username, sizeof(ev.sender_username), "alice");
    snprintf(ev.sender_user_type, sizeof(ev.sender_user_type), "User");
    assert(coding_git_webhook_should_trigger(&cfg, &ev, NULL) ==
           CODING_GIT_WEBHOOK_ACCEPT);

    cfg.auto_review_new_pr = false;
    assert(coding_git_webhook_should_trigger(&cfg, &ev, NULL) ==
           CODING_GIT_WEBHOOK_IGNORE_AUTO_REVIEW_DISABLED);
    cfg.auto_review_new_pr = true;

    ev.event_kind = CODING_GIT_EVENT_PULL_REQUEST_SYNCHRONIZE;
    assert(coding_git_webhook_should_trigger(&cfg, &ev, NULL) ==
           CODING_GIT_WEBHOOK_ACCEPT);
    ev.event_kind = CODING_GIT_EVENT_UNKNOWN;
    assert(coding_git_webhook_should_trigger(&cfg, &ev, NULL) ==
           CODING_GIT_WEBHOOK_IGNORE_NON_CODE_PR);
    cfg.event_pull_request = false;
    ev.event_kind = CODING_GIT_EVENT_PULL_REQUEST_OPENED;
    assert(coding_git_webhook_should_trigger(&cfg, &ev, NULL) ==
           CODING_GIT_WEBHOOK_IGNORE_PR_DISABLED);
    cfg.event_pull_request = true;

    ev.event_kind = CODING_GIT_EVENT_ISSUE_COMMENT_CREATED;
    ev.body_text = (char*)"@bot help";
    assert(coding_git_webhook_should_trigger(&cfg, &ev, NULL) ==
           CODING_GIT_WEBHOOK_ACCEPT);
    ev.body_text = (char*)"no mention";
    assert(coding_git_webhook_should_trigger(&cfg, &ev, NULL) ==
           CODING_GIT_WEBHOOK_IGNORE_TRIGGER_MISMATCH);
    ev.body_text = (char*)"@bot help";
    cfg.event_issue_comment = false;
    assert(coding_git_webhook_should_trigger(&cfg, &ev, NULL) ==
           CODING_GIT_WEBHOOK_IGNORE_COMMENT_DISABLED);
    cfg.event_issue_comment = true;

    snprintf(ev.sender_username, sizeof(ev.sender_username), "ci[bot]");
    assert(coding_git_webhook_should_trigger(&cfg, &ev, NULL) ==
           CODING_GIT_WEBHOOK_IGNORE_BOT);
    cfg.enabled = false;
    assert(coding_git_webhook_should_trigger(&cfg, &ev, NULL) ==
           CODING_GIT_WEBHOOK_IGNORE_DISABLED);

    printf("[PASS] binding config parse/sanitize and trigger decisions\n");
}

int
main(void)
{
    test_signatures();
    test_github_parse();
    test_gitlab_parse();
    test_gitee_parse();
    test_trigger_keywords_and_bot();
    test_binding_config_and_decisions();
    printf("ALL git webhook unit tests PASSED\n");
    return 0;
}
