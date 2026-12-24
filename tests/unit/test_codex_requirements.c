#include "cli/config/coding_config.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
write_text(const char* path, const char* content)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    size_t len = strlen(content);
    assert(fwrite(content, 1, len, fp) == len);
    assert(fclose(fp) == 0);
}

int
main(void)
{
    char tmpl[] = "/tmp/pico-req-test-XXXXXX";
    char* root = mkdtemp(tmpl);
    assert(root != NULL);

    char home[512], ws[512], ws_cfg_dir[512], req_path[512];
    snprintf(home, sizeof(home), "%s/home", root);
    snprintf(ws, sizeof(ws), "%s/ws", root);
    snprintf(ws_cfg_dir, sizeof(ws_cfg_dir), "%s/.pico-agent", ws);
    snprintf(req_path, sizeof(req_path), "%s/requirements.toml", root);

    assert(mkdir(home, 0700) == 0);
    assert(mkdir(ws, 0700) == 0);
    assert(mkdir(ws_cfg_dir, 0700) == 0);

    setenv("PICO_AGENT_HOME", home, 1);
    unsetenv("CODEX_REQUIREMENTS_FILE");
    unsetenv("PICO_AGENT_REQUIREMENTS_FILE");

    /* 1. No requirements file -> loaded == false */
    {
        pico_config_requirements_t* reqs =
            (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
        assert(reqs != NULL);
        char err[256] = {0};
        assert(pico_coding_requirements_load(reqs, false, err, sizeof(err)) == 0);
        assert(!reqs->loaded);
        assert(pico_coding_requirements_allows_sandbox(reqs, AI_SANDBOX_DANGER_FULL_ACCESS));
        assert(pico_coding_requirements_allows_approval(reqs, AI_APPROVAL_NEVER));
        assert(pico_coding_requirements_allows_web_search(reqs, "live"));
        assert(pico_coding_requirements_allows_sandbox_network(reqs, true));
        free(reqs);
    }

    /* 2. Write user config, workspace config (trusted), and profile */
    char user_cfg[512], ws_cfg[512];
    snprintf(user_cfg, sizeof(user_cfg), "%s/config.json", home);
    snprintf(ws_cfg, sizeof(ws_cfg), "%s/config.json", ws_cfg_dir);

    char user_json[1024];
    snprintf(user_json,
             sizeof(user_json),
             "{\n"
             "  \"provider\": \"openai\",\n"
             "  \"model\": \"gpt-4o\",\n"
             "  \"sandbox_mode\": \"danger-full-access\",\n"
             "  \"approval_policy\": \"never\",\n"
             "  \"web_search\": \"live\",\n"
             "  \"sandbox_network_access\": true,\n"
             "  \"profiles\": {\n"
             "    \"fast\": { \"reasoning_effort\": \"low\", \"model\": \"gpt-4o-mini\" }\n"
             "  },\n"
             "  \"projects\": {\n"
             "    \"%s\": { \"trust_level\": \"trusted\" }\n"
             "  }\n"
             "}\n",
             ws);
    write_text(user_cfg, user_json);
    write_text(ws_cfg,
               "{\n"
               "  \"max_turns\": 42,\n"
               "  \"personality\": \"terse\"\n"
               "}\n");

    /* 3. Write requirements.toml */
    write_text(req_path,
               "allowed_approval_policies = [\"untrusted\", \"on-request\"]\n"
               "allowed_sandbox_modes = [\"read-only\", \"workspace-write\"]\n"
               "allowed_web_search_modes = [\"disabled\", \"cached\"]\n"
               "allow_sandbox_network = false\n"
               "enforce_residency = \"us\"\n"
               "\n"
               "[rules]\n"
               "prefix_rules = \"\"\"\n"
               "prefix_rule(pattern=[\"rm\", \"-rf\"], decision=\"forbid\", justification=\"Blocked by admin\")\n"
               "\"\"\"\n");
    setenv("PICO_AGENT_REQUIREMENTS_FILE", req_path, 1);

    /* 4. Direct load + JSON export */
    {
        pico_config_requirements_t* reqs =
            (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
        assert(reqs != NULL);
        char err[256] = {0};
        assert(pico_coding_requirements_load(reqs, true, err, sizeof(err)) == 0);
        assert(reqs->loaded);
        assert(strcmp(reqs->source_path, req_path) == 0);
        assert(reqs->has_allowed_approval_policies);
        assert(reqs->allowed_approval[AI_APPROVAL_UNTRUSTED]);
        assert(reqs->allowed_approval[AI_APPROVAL_ON_REQUEST]);
        assert(!reqs->allowed_approval[AI_APPROVAL_NEVER]);
        assert(reqs->has_allowed_sandbox_modes);
        assert(reqs->allowed_sandbox[AI_SANDBOX_READ_ONLY]);
        assert(reqs->allowed_sandbox[AI_SANDBOX_WORKSPACE_WRITE]);
        assert(!reqs->allowed_sandbox[AI_SANDBOX_DANGER_FULL_ACCESS]);
        assert(reqs->has_allowed_web_search_modes);
        assert(reqs->allow_web_disabled && reqs->allow_web_cached && !reqs->allow_web_live);
        assert(reqs->has_allow_sandbox_network && !reqs->allow_sandbox_network);
        assert(strcmp(reqs->enforce_residency, "us") == 0);
        assert(reqs->rule_count == 1);
        assert(strcmp(reqs->rules[0].prefix, "rm -rf") == 0);
        assert(reqs->rules[0].action == AI_EXEC_RULE_FORBID);

        csilk_json_t* j = pico_coding_requirements_to_json(reqs);
        assert(j != NULL);
        assert(strcmp(csilk_json_get_string(j, "enforceResidency"), "us") == 0);
        assert(csilk_json_array_size(csilk_json_get_array(j, "allowedSandboxModes")) == 2);
        assert(csilk_json_array_size(csilk_json_get_array(j, "rules")) == 1);
        csilk_json_free(j);
        free(reqs);
    }

    /* 5. Normal load clamps violating fields and tracks real origins + layers */
    {
        pico_coding_config_t cfg;
        pico_coding_config_load_opts_t opts = {
            .strict = false,
            .ignore_user_config = false,
            .ignore_rules = true,
        };
        char err[256] = {0};
        assert(pico_coding_config_load_ex(ws, "fast", &opts, &cfg, err, sizeof(err)) == 0);
        assert(cfg.requirements_enforced);
        assert(strcmp(cfg.requirements_path, req_path) == 0);
        assert(cfg.sandbox == AI_SANDBOX_WORKSPACE_WRITE);
        assert(cfg.approval == AI_APPROVAL_ON_REQUEST);
        assert(strcmp(cfg.web_search_mode, "cached") == 0);
        assert(cfg.has_sandbox_network && !cfg.sandbox_network_access);

        assert(cfg.origin_provider == PICO_CFG_ORIGIN_USER);
        assert(cfg.origin_model == PICO_CFG_ORIGIN_PROFILE);
        assert(cfg.origin_reasoning_effort == PICO_CFG_ORIGIN_PROFILE);
        assert(cfg.origin_max_turns == PICO_CFG_ORIGIN_WORKSPACE);
        assert(cfg.origin_personality == PICO_CFG_ORIGIN_WORKSPACE);
        assert(cfg.origin_sandbox == PICO_CFG_ORIGIN_REQUIREMENTS);
        assert(cfg.origin_approval == PICO_CFG_ORIGIN_REQUIREMENTS);
        assert(cfg.origin_web_search == PICO_CFG_ORIGIN_REQUIREMENTS);
        assert(cfg.origin_sandbox_network == PICO_CFG_ORIGIN_REQUIREMENTS);

        assert(cfg.active_layer_count == 3);
        assert(strcmp(cfg.active_layer_types[0], "user") == 0);
        assert(strcmp(cfg.active_layer_types[1], "workspace") == 0);
        assert(strcmp(cfg.active_layer_types[2], "requirements") == 0);

        assert(cfg.exec_rule_count == 1);
        assert(strcmp(cfg.exec_rules[0].prefix, "rm -rf") == 0);
        assert(cfg.exec_rules[0].action == AI_EXEC_RULE_FORBID);

        assert(pico_coding_config_apply_override(&cfg, "model=gpt-4.1") == 0);
        assert(cfg.origin_model == PICO_CFG_ORIGIN_CLI);
    }

    /* 6. Strict load rejects violations */
    {
        pico_coding_config_t cfg;
        pico_coding_config_load_opts_t opts = {
            .strict = true,
            .ignore_user_config = false,
            .ignore_rules = false,
        };
        char err[256] = {0};
        assert(pico_coding_config_load_ex(ws, NULL, &opts, &cfg, err, sizeof(err)) != 0);
        assert(strstr(err, "requirements") != NULL);
    }

    unlink(req_path);
    unlink(ws_cfg);
    unlink(user_cfg);
    rmdir(ws_cfg_dir);
    rmdir(ws);
    rmdir(home);
    rmdir(root);

    printf("ALL test_codex_requirements assertions PASSED.\n");
    return 0;
}
