#pragma once

#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/coding/tools/coding_tools_diff.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/context.h"

char* coding_tool_exec_read_file(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_read_artifact(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_list_dir(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_search_files(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_apply_patch(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_shell_exec(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_shell_command(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_exec_command(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_write_stdin(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_run_checks(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_find_files(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_update_plan(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_report_finding(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_shell_start(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_shell_poll(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_shell_stop(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_view_image(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_delegate_task(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_spawn_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_send_to_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_send_input(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_wait_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_list_agents(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_close_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_resume_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_spawn_agents_on_csv(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_request_user_input(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_list_mcp_resources(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_list_mcp_resource_templates(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_read_mcp_resource(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_file_outline(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_lsp_query(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_save_memory(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_list_memories(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
char* coding_tool_exec_forget_memory(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args);
