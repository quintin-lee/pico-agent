#include "cli/config/coding_config.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/context.h"
#include "csilk/core/json/json.h"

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
    ai_tool_registry_init();

    /* 1. Verify all Codex multi-agent tools are registered & recognized */
    static const char* const k_tools[] = {
        "spawn_agent", "send_to_agent", "send_input",
        "wait_agent", "wait", "list_agents",
        "close_agent", "resume_agent", "spawn_agents_on_csv"
    };
    for (size_t i = 0; i < sizeof(k_tools) / sizeof(k_tools[0]); i++) {
        assert(ai_tool_coding_is_coding_tool(k_tools[i]));
        const ai_tool_t* t = ai_tool_find(k_tools[i]);
        assert(t != NULL);
    }

    /* 2. [agents.<role>] discovery: inline + config_file + untrusted downgrade */
    char tmpl[] = "/tmp/pico-ma-test-XXXXXX";
    char* root = mkdtemp(tmpl);
    assert(root != NULL);

    char home[512], ws[512], codex_dir[544], cfg_toml[576], role_toml[576], csv_path[544];
    snprintf(home, sizeof(home), "%s/home", root);
    snprintf(ws, sizeof(ws), "%s/ws", root);
    snprintf(codex_dir, sizeof(codex_dir), "%s/.codex", ws);
    snprintf(cfg_toml, sizeof(cfg_toml), "%s/config.toml", codex_dir);
    snprintf(role_toml, sizeof(role_toml), "%s/security_auditor.toml", codex_dir);
    snprintf(csv_path, sizeof(csv_path), "%s/items.csv", ws);

    assert(mkdir(home, 0700) == 0);
    assert(mkdir(ws, 0700) == 0);
    assert(mkdir(codex_dir, 0700) == 0);

    setenv("PICO_AGENT_HOME", home, 1);
    unsetenv("PICO_AGENT_REQUIREMENTS_FILE");
    unsetenv("CODEX_REQUIREMENTS_FILE");

    write_text(role_toml,
               "description = \"Security auditor from config_file\"\n"
               "sandbox_mode = \"workspace-write\"\n"
               "model_reasoning_effort = \"xhigh\"\n"
               "developer_instructions = \"Find security bugs\"\n");
    write_text(cfg_toml,
               "[agents]\n"
               "max_threads = 4\n"
               "job_max_runtime_seconds = 90\n"
               "\n"
               "[agents.fast_reader]\n"
               "description = \"Inline fast reader\"\n"
               "model = \"gpt-4o-mini\"\n"
               "sandbox_mode = \"workspace-write\"\n"
               "max_turns = 6\n"
               "\n"
               "[agents.sec_audit]\n"
               "config_file = \"security_auditor.toml\"\n");

    pico_coding_config_t cfg;
    pico_coding_config_load(ws, NULL, &cfg);
    assert(cfg.subagent_job_max_runtime_sec == 90);

    /* Untrusted workspace: workspace-write MUST be downgraded to read-only */
    coding_subagent_def_t def;
    assert(coding_subagent_find_def(ws, "fast_reader", &def));
    assert(strcmp(def.source, "workspace") == 0);
    assert(strcmp(def.model, "gpt-4o-mini") == 0);
    assert(def.max_turns == 6);
    assert(def.mode == AI_SANDBOX_READ_ONLY);

    assert(coding_subagent_find_def(ws, "sec_audit", &def));
    assert(strcmp(def.reasoning_effort, "xhigh") == 0);
    assert(strstr(def.system_prompt, "Find security bugs") != NULL);
    assert(def.mode == AI_SANDBOX_READ_ONLY);

    /* Trusted workspace: workspace-write preserved */
    assert(pico_coding_config_set_trust(ws, true, NULL, 0) == 0);
    assert(coding_subagent_find_def(ws, "fast_reader", &def));
    assert(def.mode == AI_SANDBOX_WORKSPACE_WRITE);

    /* 3. spawn_agents_on_csv validation: read-only rejects output_csv_path */
    write_text(csv_path, "id,target\n\"a,1\",\"src/main.c\"\n\"b\"\"2\",\"src/foo.c\"\n");
    {
        ai_tool_context_t ctx = {0};
        snprintf(ctx.workspace_root, sizeof(ctx.workspace_root), "%s", ws);
        ctx.sandbox_mode = AI_SANDBOX_READ_ONLY;
        const ai_tool_t* csv_tool = ai_tool_find("spawn_agents_on_csv");
        assert(csv_tool != NULL);

        csilk_json_t* args = csilk_json_object();
        csilk_json_add_string(args, "csv_path", "items.csv");
        csilk_json_add_string(args, "instruction", "Check {target}");
        csilk_json_add_string(args, "output_csv_path", "out.csv");
        char* out = csv_tool->execute(csv_tool, &ctx, args);
        csilk_json_free(args);
        assert(out != NULL);
        assert(strstr(out, "read-only") != NULL);
        free(out);
    }

    /* 4. resume_agent on non-existent id fails cleanly */
    {
        coding_subagent_info_t info;
        char err[128] = {0};
        assert(coding_subagent_resume("sa_missing_999", &info, err, sizeof(err)) != 0);
        assert(err[0] != '\0');
    }

    /* 5. Config override for agents.job_max_runtime_seconds */
    assert(pico_coding_config_apply_override(&cfg, "agents.job_max_runtime_seconds=45") == 0);
    assert(cfg.subagent_job_max_runtime_sec == 45);
    assert(pico_coding_config_apply_override(&cfg, "agents.job_max_runtime_seconds=1") != 0);

    coding_subagent_shutdown_all();
    unlink(csv_path);
    unlink(role_toml);
    unlink(cfg_toml);
    rmdir(codex_dir);
    rmdir(ws);
    char user_cfg[544];
    snprintf(user_cfg, sizeof(user_cfg), "%s/config.json", home);
    unlink(user_cfg);
    rmdir(home);
    rmdir(root);

    printf("ALL test_codex_multiagent assertions PASSED.\n");
    return 0;
}
