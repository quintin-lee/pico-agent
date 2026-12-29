/**
 * @file test_config_requirements_units.c
 * @brief Direct unit tests for the requirements policy layer
 *        (src/cli/config/coding_config_requirements*.c). Requirements files
 *        are the mandatory org-level floor that clamps sandbox mode, approval
 *        policy, web search and exec rules below whatever the user or CLI
 *        requested; a regression here can silently *weaken* security posture.
 *        The tests drive the real loader through PICO_AGENT_REQUIREMENTS_FILE
 *        (TOML on disk) plus hand-built requirement structs for the clamping
 *        and enforcement evaluators.
 */
#include "cli/config/coding_config.h"
#include "cli/config/coding_config_requirements_priv.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char g_dir[512];
static char g_req_path[600];

static void
setup_dir(void)
{
    strcpy(g_dir, "/tmp/pico-req-test-XXXXXX");
    assert(mkdtemp(g_dir) != NULL);
    snprintf(g_req_path, sizeof(g_req_path), "%s/requirements.toml", g_dir);
}

static void
teardown_dir(void)
{
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
    if (system(cmd) != 0) {
        /* best effort */
    }
    unsetenv("PICO_AGENT_REQUIREMENTS_FILE");
    unsetenv("CODEX_REQUIREMENTS_FILE");
}

static void
write_req(const char* body)
{
    FILE* f = fopen(g_req_path, "w");
    assert(f != NULL);
    fputs(body, f);
    fclose(f);
}

/* ---- origin strings ---- */

static void
test_origin_to_string(void)
{
    assert(strcmp(pico_cfg_origin_to_string(PICO_CFG_ORIGIN_USER), "user") == 0);
    assert(strcmp(pico_cfg_origin_to_string(PICO_CFG_ORIGIN_WORKSPACE), "workspace") == 0);
    assert(strcmp(pico_cfg_origin_to_string(PICO_CFG_ORIGIN_PROFILE), "profile") == 0);
    assert(strcmp(pico_cfg_origin_to_string(PICO_CFG_ORIGIN_CLI), "cli") == 0);
    assert(strcmp(pico_cfg_origin_to_string(PICO_CFG_ORIGIN_REQUIREMENTS), "requirements") == 0);
    assert(strcmp(pico_cfg_origin_to_string((pico_cfg_origin_t)99), "default") == 0);
}

/* ---- add_or_replace_rule ---- */

static void
test_add_or_replace_rule(void)
{
    ai_exec_policy_rule_t rules[AI_MAX_EXEC_POLICY_RULES];
    memset(rules, 0, sizeof(rules));
    size_t count = 0;

    coding_config_requirements_priv_add_or_replace_rule(
        rules, &count, "git status", AI_EXEC_RULE_ALLOW, "read-only");
    assert(count == 1);
    assert(strcmp(rules[0].prefix, "git status") == 0);
    assert(rules[0].action == AI_EXEC_RULE_ALLOW);
    assert(strcmp(rules[0].justification, "read-only") == 0);

    /* Re-adding the same prefix replaces in place (does not append). */
    coding_config_requirements_priv_add_or_replace_rule(
        rules, &count, "git status", AI_EXEC_RULE_FORBID, "now blocked");
    assert(count == 1);
    assert(rules[0].action == AI_EXEC_RULE_FORBID);
    assert(strcmp(rules[0].justification, "now blocked") == 0);

    /* A different prefix appends. */
    coding_config_requirements_priv_add_or_replace_rule(
        rules, &count, "npm publish", AI_EXEC_RULE_FORBID, NULL);
    assert(count == 2);
    assert(rules[1].action == AI_EXEC_RULE_FORBID);
    assert(rules[1].justification[0] == '\0');

    /* Invalid inputs are ignored. */
    size_t before = count;
    coding_config_requirements_priv_add_or_replace_rule(
        rules, &count, "", AI_EXEC_RULE_ALLOW, NULL);
    coding_config_requirements_priv_add_or_replace_rule(
        rules, &count, "x", AI_EXEC_RULE_NONE, NULL);
    coding_config_requirements_priv_add_or_replace_rule(
        NULL, &count, "y", AI_EXEC_RULE_ALLOW, NULL);
    coding_config_requirements_priv_add_or_replace_rule(
        rules, NULL, "z", AI_EXEC_RULE_ALLOW, NULL);
    assert(count == before);
}

/* ---- loader through a real TOML file ---- */

static void
test_load_full_requirements(void)
{
    write_req(
        "allowed_approval_policies = [\"untrusted\", \"on-request\"]\n"
        "allowed_sandbox_modes = [\"read-only\", \"workspace-write\"]\n"
        "allowed_web_search_modes = [\"disabled\", \"cached\"]\n"
        "allow_sandbox_network = false\n"
        "enforce_residency = \"eu\"\n"
        "\n"
        "[rules]\n"
        "prefix_rules = \"\"\"\n"
        "prefix_rule(pattern=[\"rm\", \"-rf\"], decision=\"forbid\", justification=\"Admin policy\")\n"
        "\"\"\"\n");
    assert(setenv("PICO_AGENT_REQUIREMENTS_FILE", g_req_path, 1) == 0);

    pico_config_requirements_t req;
    char err[256];
    assert(pico_coding_requirements_load(&req, true, err, sizeof(err)) == 0);
    assert(req.loaded == true);
    assert(strcmp(req.source_path, g_req_path) == 0);

    /* Approval: untrusted + on-request allowed, others not. */
    assert(req.has_allowed_approval_policies == true);
    assert(req.allowed_approval[AI_APPROVAL_UNTRUSTED] == true);
    assert(req.allowed_approval[AI_APPROVAL_ON_REQUEST] == true);
    assert(req.allowed_approval[AI_APPROVAL_ON_FAILURE] == false);
    assert(req.allowed_approval[AI_APPROVAL_NEVER] == false);

    /* Sandbox: read-only + workspace-write allowed, danger-full-access not. */
    assert(req.has_allowed_sandbox_modes == true);
    assert(req.allowed_sandbox[AI_SANDBOX_READ_ONLY] == true);
    assert(req.allowed_sandbox[AI_SANDBOX_WORKSPACE_WRITE] == true);
    assert(req.allowed_sandbox[AI_SANDBOX_DANGER_FULL_ACCESS] == false);

    /* Web search: disabled + cached allowed, live not. */
    assert(req.has_allowed_web_search_modes == true);
    assert(req.allow_web_disabled == true);
    assert(req.allow_web_cached == true);
    assert(req.allow_web_live == false);

    /* Network denied, residency enforced. */
    assert(req.has_allow_sandbox_network == true);
    assert(req.allow_sandbox_network == false);
    assert(strcmp(req.enforce_residency, "eu") == 0);

    /* The prefix_rule from the embedded rules text was parsed. */
    assert(req.rule_count == 1);
    assert(strcmp(req.rules[0].prefix, "rm -rf") == 0);
    assert(req.rules[0].action == AI_EXEC_RULE_FORBID);
    assert(strcmp(req.rules[0].justification, "Admin policy") == 0);
}

static void
test_load_empty_and_missing(void)
{
    pico_config_requirements_t req;
    char err[256];

    /* No env var: nothing loaded, but not an error. */
    unsetenv("PICO_AGENT_REQUIREMENTS_FILE");
    unsetenv("CODEX_REQUIREMENTS_FILE");
    assert(pico_coding_requirements_load(&req, false, err, sizeof(err)) == 0);
    assert(req.loaded == false);
    assert(req.rule_count == 0);

    /* A missing file (non-strict) is not an error and loads nothing. */
    setenv("PICO_AGENT_REQUIREMENTS_FILE", "/nonexistent/req-file.toml", 1);
    assert(pico_coding_requirements_load(&req, false, err, sizeof(err)) == 0);
    assert(req.loaded == false);

    /* NULL out is rejected. */
    assert(pico_coding_requirements_load(NULL, false, err, sizeof(err)) == -1);
    unsetenv("PICO_AGENT_REQUIREMENTS_FILE");
}

static void
test_load_strict_invalid_values(void)
{
    /* An invalid sandbox mode is rejected under strict. */
    write_req("allowed_sandbox_modes = [\"read-only\", \"turbo\"]\n");
    assert(setenv("PICO_AGENT_REQUIREMENTS_FILE", g_req_path, 1) == 0);
    pico_config_requirements_t req;
    char err[256];
    assert(pico_coding_requirements_load(&req, true, err, sizeof(err)) == -1);
    /* On failure the struct is zeroed (fail closed). */
    assert(req.loaded == false);
    assert(req.rule_count == 0);

    /* The same file is tolerated (mode ignored) under non-strict. */
    assert(pico_coding_requirements_load(&req, false, err, sizeof(err)) == 0);
    unsetenv("PICO_AGENT_REQUIREMENTS_FILE");
}

static void
test_load_rules_array_and_file(void)
{
    /* A second .rules file referenced via rules_file (resolved relative to
     * the CWD, so use an absolute path). Note: the inline `rules` array path
     * is not exercised here because the Codex TOML subset represents `[[...]]`
     * as an array-of-arrays while req_merge_rule_array expects flat objects,
     * so that branch is unreachable through TOML; it remains covered by the
     * direct add_or_replace_rule tests above. */
    char rules_path[600];
    snprintf(rules_path, sizeof(rules_path), "%s/extra.rules", g_dir);
    FILE* f = fopen(rules_path, "w");
    assert(f != NULL);
    fputs("prefix_rule(pattern=[\"sudo\"], decision=\"forbid\", justification=\"no sudo\")\n", f);
    fclose(f);

    write_req("[rules]\n");
    char line[700];
    snprintf(line, sizeof(line), "rules_file = \"%s\"\n", rules_path);
    /* Append the rules_file line to the [rules] table. */
    f = fopen(g_req_path, "a");
    assert(f != NULL);
    fputs(line, f);
    fclose(f);
    assert(setenv("PICO_AGENT_REQUIREMENTS_FILE", g_req_path, 1) == 0);

    pico_config_requirements_t req;
    char err[256];
    assert(pico_coding_requirements_load(&req, false, err, sizeof(err)) == 0);
    assert(req.rule_count == 1);
    assert(strcmp(req.rules[0].prefix, "sudo") == 0);
    assert(req.rules[0].action == AI_EXEC_RULE_FORBID);
    assert(strcmp(req.rules[0].justification, "no sudo") == 0);
    unsetenv("PICO_AGENT_REQUIREMENTS_FILE");
}

/* ---- clamping evaluators on a hand-built requirement ---- */

static pico_config_requirements_t
make_req(void)
{
    pico_config_requirements_t req;
    memset(&req, 0, sizeof(req));
    req.loaded = true;
    snprintf(req.source_path, sizeof(req.source_path), "/hand/built.toml");
    return req;
}

static void
test_clamp_sandbox(void)
{
    pico_config_requirements_t req = make_req();
    req.has_allowed_sandbox_modes = true;
    req.allowed_sandbox[AI_SANDBOX_READ_ONLY] = true;
    req.allowed_sandbox[AI_SANDBOX_WORKSPACE_WRITE] = true;
    /* danger-full-access disallowed. */

    bool clamped = false;
    assert(pico_coding_requirements_clamp_sandbox(
               &req, AI_SANDBOX_DANGER_FULL_ACCESS, &clamped) == AI_SANDBOX_WORKSPACE_WRITE);
    assert(clamped == true);

    /* An allowed mode passes through unclamped. */
    clamped = false;
    assert(pico_coding_requirements_clamp_sandbox(
               &req, AI_SANDBOX_READ_ONLY, &clamped) == AI_SANDBOX_READ_ONLY);
    assert(clamped == false);

    /* No constraint: everything passes. */
    pico_config_requirements_t open_req = make_req();
    clamped = false;
    assert(pico_coding_requirements_clamp_sandbox(
               &open_req, AI_SANDBOX_DANGER_FULL_ACCESS, &clamped) == AI_SANDBOX_DANGER_FULL_ACCESS);
    assert(clamped == false);
}

static void
test_clamp_approval(void)
{
    pico_config_requirements_t req = make_req();
    req.has_allowed_approval_policies = true;
    req.allowed_approval[AI_APPROVAL_UNTRUSTED] = true;
    req.allowed_approval[AI_APPROVAL_ON_REQUEST] = true;
    /* on-failure and never disallowed. */

    bool clamped = false;
    assert(pico_coding_requirements_clamp_approval(
               &req, AI_APPROVAL_NEVER, &clamped) == AI_APPROVAL_ON_REQUEST);
    assert(clamped == true);

    clamped = false;
    assert(pico_coding_requirements_clamp_approval(
               &req, AI_APPROVAL_ON_REQUEST, &clamped) == AI_APPROVAL_ON_REQUEST);
    assert(clamped == false);
}

static void
test_clamp_web_search(void)
{
    pico_config_requirements_t req = make_req();
    req.has_allowed_web_search_modes = true;
    req.allow_web_disabled = true;
    req.allow_web_cached = true;
    /* live disallowed. */

    char out[16];
    bool clamped = false;
    pico_coding_requirements_clamp_web_search(&req, "live", out, sizeof(out), &clamped);
    assert(strcmp(out, "cached") == 0);
    assert(clamped == true);

    clamped = false;
    pico_coding_requirements_clamp_web_search(&req, "cached", out, sizeof(out), &clamped);
    assert(strcmp(out, "cached") == 0);
    assert(clamped == false);

    /* NULL/empty requested defaults to disabled. */
    pico_coding_requirements_clamp_web_search(&req, NULL, out, sizeof(out), &clamped);
    assert(strcmp(out, "disabled") == 0);
}

static void
test_allows_helpers(void)
{
    pico_config_requirements_t req = make_req();
    req.has_allowed_sandbox_modes = true;
    req.allowed_sandbox[AI_SANDBOX_READ_ONLY] = true;
    req.has_allow_sandbox_network = true;
    req.allow_sandbox_network = false;
    req.has_allowed_web_search_modes = true;
    req.allow_web_live = false;
    req.allow_web_cached = true;
    req.allow_web_disabled = true;

    assert(pico_coding_requirements_allows_sandbox(&req, AI_SANDBOX_READ_ONLY) == true);
    assert(pico_coding_requirements_allows_sandbox(&req, AI_SANDBOX_DANGER_FULL_ACCESS) == false);
    assert(pico_coding_requirements_allows_sandbox_network(&req, true) == false);
    assert(pico_coding_requirements_allows_sandbox_network(&req, false) == true);
    assert(pico_coding_requirements_allows_web_search(&req, "live") == false);
    assert(pico_coding_requirements_allows_web_search(&req, "cached") == true);
    assert(pico_coding_requirements_allows_web_search(&req, "disabled") == true);
    assert(pico_coding_requirements_allows_web_search(&req, "unknown") == false);

    /* An unloaded / unconstrained requirement allows everything. */
    pico_config_requirements_t none;
    memset(&none, 0, sizeof(none));
    assert(pico_coding_requirements_allows_sandbox(&none, AI_SANDBOX_DANGER_FULL_ACCESS) == true);
    assert(pico_coding_requirements_allows_sandbox(NULL, AI_SANDBOX_READ_ONLY) == true);
}

/* ---- enforce_config ---- */

static void
test_enforce_config_clamps(void)
{
    pico_config_requirements_t req = make_req();
    req.has_allowed_sandbox_modes = true;
    req.allowed_sandbox[AI_SANDBOX_READ_ONLY] = true;
    req.has_allow_sandbox_network = true;
    req.allow_sandbox_network = false;
    coding_config_requirements_priv_add_or_replace_rule(
        req.rules, &req.rule_count, "rm -rf", AI_EXEC_RULE_FORBID, "admin");

    pico_coding_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.has_sandbox = true;
    cfg.sandbox = AI_SANDBOX_DANGER_FULL_ACCESS;
    cfg.has_sandbox_network = true;
    cfg.sandbox_network_access = true;

    char err[256];
    /* Non-reject mode clamps instead of failing. */
    assert(pico_coding_requirements_enforce_config(
               &req, &cfg, false, err, sizeof(err)) == 0);
    assert(cfg.requirements_enforced == true);
    assert(cfg.sandbox == AI_SANDBOX_READ_ONLY);
    assert(cfg.sandbox_network_access == false);
    assert(cfg.origin_sandbox == PICO_CFG_ORIGIN_REQUIREMENTS);
    /* The mandatory exec rule was injected. */
    assert(cfg.exec_rule_count == 1);
    assert(strcmp(cfg.exec_rules[0].prefix, "rm -rf") == 0);
    assert(cfg.exec_rules[0].action == AI_EXEC_RULE_FORBID);
}

static void
test_enforce_config_rejects(void)
{
    pico_config_requirements_t req = make_req();
    req.has_allowed_sandbox_modes = true;
    req.allowed_sandbox[AI_SANDBOX_READ_ONLY] = true;

    pico_coding_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.has_sandbox = true;
    cfg.sandbox = AI_SANDBOX_DANGER_FULL_ACCESS;

    char err[256];
    /* Reject mode fails on an explicit disallowed sandbox. */
    assert(pico_coding_requirements_enforce_config(
               &req, &cfg, true, err, sizeof(err)) == -1);
    assert(strstr(err, "disallowed by requirements") != NULL);

    /* NULL/unloaded inputs are no-ops, not errors. */
    assert(pico_coding_requirements_enforce_config(NULL, &cfg, true, err, sizeof(err)) == 0);
    pico_config_requirements_t none;
    memset(&none, 0, sizeof(none));
    assert(pico_coding_requirements_enforce_config(&none, &cfg, true, err, sizeof(err)) == 0);
}

/* ---- to_json ---- */

static void
test_to_json(void)
{
    pico_config_requirements_t req = make_req();
    req.has_allowed_sandbox_modes = true;
    req.allowed_sandbox[AI_SANDBOX_READ_ONLY] = true;
    req.has_allow_sandbox_network = true;
    req.allow_sandbox_network = false;
    snprintf(req.enforce_residency, sizeof(req.enforce_residency), "eu");
    coding_config_requirements_priv_add_or_replace_rule(
        req.rules, &req.rule_count, "git status", AI_EXEC_RULE_ALLOW, "ok");

    csilk_json_t* j = pico_coding_requirements_to_json(&req);
    assert(j != NULL);
    assert(strcmp(csilk_json_get_string(j, "sourcePath"), "/hand/built.toml") == 0);
    assert(csilk_json_as_bool(csilk_json_get(j, "allowSandboxNetwork"), true) == false);
    assert(strcmp(csilk_json_get_string(j, "enforceResidency"), "eu") == 0);
    const csilk_json_t* rules = csilk_json_get_array(j, "rules");
    assert(rules != NULL && csilk_json_array_size(rules) == 1);
    const csilk_json_t* r0 = csilk_json_array_get(rules, 0);
    assert(strcmp(csilk_json_get_string(r0, "prefix"), "git status") == 0);
    assert(strcmp(csilk_json_get_string(r0, "action"), "allow") == 0);
    csilk_json_free(j);

    /* Unloaded requirement yields NULL. */
    pico_config_requirements_t none;
    memset(&none, 0, sizeof(none));
    assert(pico_coding_requirements_to_json(&none) == NULL);
    assert(pico_coding_requirements_to_json(NULL) == NULL);
}

int
main(void)
{
    setup_dir();
    test_origin_to_string();
    test_add_or_replace_rule();
    test_load_full_requirements();
    test_load_empty_and_missing();
    test_load_strict_invalid_values();
    test_load_rules_array_and_file();
    test_clamp_sandbox();
    test_clamp_approval();
    test_clamp_web_search();
    test_allows_helpers();
    test_enforce_config_clamps();
    test_enforce_config_rejects();
    test_to_json();
    teardown_dir();
    printf("PASS test_config_requirements_units\n");
    return 0;
}