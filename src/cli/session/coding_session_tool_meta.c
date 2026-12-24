#include "cli/session/coding_session_priv.h"

#include <stdio.h>
#include <string.h>

pico_tool_category_t
pico_cli_tool_category(const char* name)
{
    if (!name || !name[0]) {
        return PICO_TOOL_CAT_OTHER;
    }
    if (strcmp(name, "read_file") == 0 || strcmp(name, "list_dir") == 0 ||
        strcmp(name, "search_files") == 0 || strcmp(name, "find_files") == 0 ||
        strcmp(name, "file_outline") == 0 || strcmp(name, "lsp_query") == 0) {
        return PICO_TOOL_CAT_EXPLORE;
    }
    if (strcmp(name, "apply_patch") == 0) {
        return PICO_TOOL_CAT_EDIT;
    }
    if (strcmp(name, "shell_exec") == 0 || strcmp(name, "shell_command") == 0 ||
        strcmp(name, "exec_command") == 0 || strcmp(name, "shell_start") == 0 ||
        strcmp(name, "shell_poll") == 0 || strcmp(name, "shell_stop") == 0 ||
        strcmp(name, "write_stdin") == 0 || strcmp(name, "!shell") == 0) {
        return PICO_TOOL_CAT_EXEC;
    }
    if (strcmp(name, "run_checks") == 0) {
        return PICO_TOOL_CAT_CHECK;
    }
    if (strcmp(name, "web_search") == 0 || strcmp(name, "fetch_webpage") == 0) {
        return PICO_TOOL_CAT_WEB;
    }
    if (strcmp(name, "delegate_task") == 0 || strcmp(name, "spawn_agent") == 0 ||
        strcmp(name, "send_to_agent") == 0 || strcmp(name, "send_input") == 0 ||
        strcmp(name, "wait_agent") == 0 || strcmp(name, "wait") == 0 ||
        strcmp(name, "resume_agent") == 0 || strcmp(name, "list_agents") == 0 ||
        strcmp(name, "close_agent") == 0 || strcmp(name, "spawn_agents_on_csv") == 0) {
        return PICO_TOOL_CAT_AGENT;
    }
    if (strcmp(name, "update_plan") == 0 || strcmp(name, "request_user_input") == 0) {
        return PICO_TOOL_CAT_PLAN;
    }
    if (strcmp(name, "save_memory") == 0 || strcmp(name, "list_memories") == 0 ||
        strcmp(name, "forget_memory") == 0) {
        return PICO_TOOL_CAT_MEMORY;
    }
    if (strcmp(name, "list_mcp_resources") == 0 ||
        strcmp(name, "list_mcp_resource_templates") == 0 ||
        strcmp(name, "read_mcp_resource") == 0 || strncmp(name, "mcp__", 5) == 0) {
        return PICO_TOOL_CAT_MCP;
    }
    return PICO_TOOL_CAT_OTHER;
}

const char*
pico_cli_tool_display_verb(const char* name, char* buf, size_t cap)
{
    if (!name || !name[0]) {
        return "Tool";
    }
    static const struct {
        const char* raw;
        const char* verb;
    } k_verbs[] = {
        {"read_file", "Read"},
        {"list_dir", "List"},
        {"search_files", "Search"},
        {"find_files", "Find"},
        {"file_outline", "Outline"},
        {"lsp_query", "LSP"},
        {"apply_patch", "Edit"},
        {"shell_exec", "Bash"},
        {"shell_command", "Bash"},
        {"exec_command", "Bash"},
        {"shell_start", "Bash (bg)"},
        {"shell_poll", "Terminal"},
        {"write_stdin", "Terminal"},
        {"shell_stop", "Stop"},
        {"!shell", "Shell"},
        {"run_checks", "Checks"},
        {"view_image", "Image"},
        {"web_search", "WebSearch"},
        {"fetch_webpage", "Fetch"},
        {"update_plan", "Plan"},
        {"request_user_input", "AskUser"},
        {"delegate_task", "Agent"},
        {"spawn_agent", "Agent"},
        {"send_to_agent", "SendAgent"},
        {"send_input", "SendAgent"},
        {"wait_agent", "WaitAgent"},
        {"wait", "WaitAgent"},
        {"resume_agent", "ResumeAgent"},
        {"list_agents", "Agents"},
        {"close_agent", "CloseAgent"},
        {"spawn_agents_on_csv", "BatchAgents"},
        {"save_memory", "SaveMemory"},
        {"list_memories", "Memories"},
        {"forget_memory", "ForgetMemory"},
        {"list_mcp_resources", "MCP List"},
        {"list_mcp_resource_templates", "MCP List"},
        {"read_mcp_resource", "MCP Read"},
    };
    for (size_t i = 0; i < sizeof(k_verbs) / sizeof(k_verbs[0]); i++) {
        if (strcmp(name, k_verbs[i].raw) == 0) {
            return k_verbs[i].verb;
        }
    }
    if (strncmp(name, "mcp__", 5) == 0 && buf && cap > 0) {
        const char* srv = name + 5;
        const char* sep = strstr(srv, "__");
        if (sep && sep > srv && sep[2] != '\0') {
            snprintf(buf, cap, "MCP %.*s/%s", (int)(sep - srv), srv, sep + 2);
            return buf;
        }
    }
    return name;
}

void
pico_cli_format_duration_ms(int64_t ms, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    if (ms < 0) {
        out[0] = '\0';
        return;
    }
    if (ms < 1000) {
        snprintf(out, cap, "%lldms", (long long)ms);
    } else if (ms < 60000) {
        snprintf(out, cap, "%.1fs", (double)ms / 1000.0);
    } else {
        long long sec = (long long)(ms / 1000);
        snprintf(out, cap, "%lldm%02llds", sec / 60, sec % 60);
    }
}
