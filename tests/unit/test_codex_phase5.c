#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/tools/registry.h"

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
    size_t n = strlen(content);
    assert(fwrite(content, 1, n, fp) == n);
    fclose(fp);
}

static void
test_mcp_resource_templates_tool(void)
{
    ai_tool_registry_init();

    assert(ai_tool_coding_is_coding_tool("list_mcp_resource_templates"));
    const ai_tool_t* t = ai_tool_find("list_mcp_resource_templates");
    assert(t != NULL);
    assert(t->parallel_safe == true);
    assert(t->is_mutation == false);
    assert(t->is_coding_tool == true);
    assert(t->risk == AI_RISK_READ_ONLY);

    printf("  [PASS] list_mcp_resource_templates registration\n");
}

static void
test_skills_openai_yaml_metadata(void)
{
    char tmpl[] = "/tmp/pico-phase5-skills-XXXXXX";
    char* root = mkdtemp(tmpl);
    assert(root != NULL);

    char home[512], ws[512], dir_a[640], agents_a[700], dir_b[640], agents_b[700];
    snprintf(home, sizeof(home), "%s/home", root);
    snprintf(ws, sizeof(ws), "%s/ws", root);
    snprintf(dir_a, sizeof(dir_a), "%s/.agents/skills/skill-a", ws);
    snprintf(agents_a, sizeof(agents_a), "%s/agents", dir_a);
    snprintf(dir_b, sizeof(dir_b), "%s/.agents/skills/skill-b", ws);
    snprintf(agents_b, sizeof(agents_b), "%s/agents", dir_b);

    char cmd[2048];
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s' '%s' '%s'", home, agents_a, agents_b);
    assert(system(cmd) == 0);

    setenv("PICO_AGENT_HOME", home, 1);

    char p[768];
    snprintf(p, sizeof(p), "%s/SKILL.md", dir_a);
    write_text(p,
               "---\n"
               "name: skill-a\n"
               "description: Skill A full description\n"
               "---\n"
               "Body of skill A.\n");
    snprintf(p, sizeof(p), "%s/openai.yaml", agents_a);
    write_text(p,
               "interface:\n"
               "  display_name: \"Skill Alpha\" # inline comment\n"
               "  short_description: 'Alpha short desc'\n"
               "  default_prompt: \"Run $skill-a for alpha #1\"\n"
               "policy:\n"
               "  allow_implicit_invocation: false\n");

    snprintf(p, sizeof(p), "%s/SKILL.md", dir_b);
    write_text(p,
               "---\n"
               "name: skill-b\n"
               "description: Skill B fallback description\n"
               "---\n"
               "Body of skill B.\n");
    snprintf(p, sizeof(p), "%s/openai.yaml", agents_b);
    write_text(p,
               "interface:\n"
               "  display_name: Skill Beta\n"
               "  short_description: Beta short desc\n");

    coding_skill_meta_t items[16];
    size_t n = coding_skills_discover(ws, items, 16);
    assert(n == 2);

    bool found_a = false, found_b = false;
    for (size_t i = 0; i < n; i++) {
        if (strcmp(items[i].name, "skill-a") == 0) {
            found_a = true;
            assert(strcmp(items[i].display_name, "Skill Alpha") == 0);
            assert(strcmp(items[i].short_description, "Alpha short desc") == 0);
            assert(strcmp(items[i].default_prompt, "Run $skill-a for alpha #1") == 0);
            assert(items[i].allow_implicit_invocation == false);
        } else if (strcmp(items[i].name, "skill-b") == 0) {
            found_b = true;
            assert(strcmp(items[i].display_name, "Skill Beta") == 0);
            assert(strcmp(items[i].short_description, "Beta short desc") == 0);
            assert(items[i].allow_implicit_invocation == true);
        }
    }
    assert(found_a && found_b);

    char* l1 = coding_skills_build_l1_prompt(ws);
    assert(l1 != NULL);
    assert(strstr(l1, "skill-a") == NULL);
    assert(strstr(l1, "skill-b") != NULL);
    assert(strstr(l1, "Beta short desc") != NULL);
    free(l1);

    char attached[128] = {0};
    char* expanded = coding_skills_expand_dollar_mentions(
        ws, "Please use $skill-a now.", attached, sizeof(attached));
    assert(expanded != NULL);
    assert(strstr(attached, "skill-a") != NULL);
    assert(strstr(expanded, "Body of skill A.") != NULL);
    free(expanded);

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    (void)system(cmd);
    printf("  [PASS] skills agents/openai.yaml metadata & L1/explicit invocation\n");
}

static void
test_mcp_list_resource_templates_stdio_mock(void)
{
    char tmpl[] = "/tmp/pico-phase5-mcp-XXXXXX";
    char* root = mkdtemp(tmpl);
    assert(root != NULL);

    char home[512], ws[512], mock_py[640], mcp_json[640];
    snprintf(home, sizeof(home), "%s/home", root);
    snprintf(ws, sizeof(ws), "%s/ws", root);
    snprintf(mock_py, sizeof(mock_py), "%s/mock_mcp.py", root);
    snprintf(mcp_json, sizeof(mcp_json), "%s/mcp.json", home);

    char cmd[1280];
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s' '%s'", home, ws);
    assert(system(cmd) == 0);

    write_text(mock_py,
               "import json, sys\n"
               "for line in sys.stdin:\n"
               "    line = line.strip()\n"
               "    if not line: continue\n"
               "    req = json.loads(line)\n"
               "    mid = req.get('id')\n"
               "    method = req.get('method', '')\n"
               "    if method == 'initialize':\n"
               "        res = {'protocolVersion': '2024-11-05', 'capabilities': {'resources': {}}, 'serverInfo': {'name': 'mock-tpl', 'version': '1.0'}}\n"
               "    elif method == 'notifications/initialized':\n"
               "        continue\n"
               "    elif method == 'resources/templates/list':\n"
               "        res = {'resourceTemplates': [{'uriTemplate': 'repo:///{path}', 'name': 'repo-file', 'mimeType': 'text/plain'}]}\n"
               "    else:\n"
               "        res = {}\n"
               "    if mid is not None:\n"
               "        sys.stdout.write(json.dumps({'jsonrpc': '2.0', 'id': mid, 'result': res}) + '\\n')\n"
               "        sys.stdout.flush()\n");

    char cfg[1024];
    snprintf(cfg,
             sizeof(cfg),
             "{\"mcpServers\":{\"tplsrv\":{\"command\":\"python3\",\"args\":[\"%s\"]}}}\n",
             mock_py);
    write_text(mcp_json, cfg);

    setenv("PICO_AGENT_HOME", home, 1);
    coding_local_mcp_invalidate_cache();

    char err[256] = {0};
    char* out = coding_local_mcp_list_resource_templates(ws, "tplsrv", err, sizeof(err));
    assert(out != NULL);
    assert(strstr(out, "repo:///{path}") != NULL);
    assert(strstr(out, "\"server\":\"tplsrv\"") != NULL);
    assert(strstr(out, "\"ok\":true") != NULL);
    free(out);

    coding_local_mcp_invalidate_cache();
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    (void)system(cmd);
    printf("  [PASS] MCP stdio resources/templates/list E2E\n");
}

int
main(void)
{
    printf("=== test_codex_phase5 ===\n");
    test_mcp_resource_templates_tool();
    test_skills_openai_yaml_metadata();
    test_mcp_list_resource_templates_stdio_mock();
    printf("ALL PHASE 5 UNIT TESTS PASSED\n");
    return 0;
}
