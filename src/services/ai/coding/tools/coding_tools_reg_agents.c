#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/tools/coding_tools_reg_priv.h"
#include "services/ai/tools/schema.h"

void
coding_tools_priv_register_agents_and_ext(void)
{
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "task", "string", "Sub-task prompt");
        static const char* const k_modes[] = {"read-only", "workspace-write"};
        ai_schema_add_prop_enum(s, "mode", "Sandbox (def read-only)", k_modes, 2);
        ai_schema_add_prop(s, "max_turns", "integer", "Max turns (def 10)");
        ai_schema_add_prop(s, "model", "string", "Model override");
        ai_schema_add_prop(s, "role", "string", "auto/explorer/reviewer/worker/custom");
        static const char* const k_efforts[] = {"auto", "low", "medium", "high"};
        ai_schema_add_prop_enum(s, "reasoning_effort", "Effort", k_efforts, 4);
        ai_schema_add_prop(s, "background", "boolean", "Async (def false)");
        ai_schema_add_prop(s, "fork_context", "boolean", "Inherit context");
        ai_schema_add_prop(s, "cwd", "string", "Subdir");
        static const char* const k_iso_d[] = {"none", "worktree"};
        ai_schema_add_prop_enum(s, "isolation", "Git worktree", k_iso_d, 2);
        ai_schema_add_required(s, "task");
        ai_tool_t t = {
            .name = "delegate_task",
            .description = "Delegate a bounded sub-task (sync default; auto role).",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_delegate_task,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "task", "string", "Sub-task prompt");
        ai_schema_add_prop(s, "role", "string", "auto/explorer/reviewer/worker/custom");
        ai_schema_add_prop(s, "nickname", "string", "Label");
        static const char* const k_modes[] = {"read-only", "workspace-write"};
        ai_schema_add_prop_enum(s, "mode", "Sandbox", k_modes, 2);
        ai_schema_add_prop(s, "max_turns", "integer", "Max turns (def 10)");
        ai_schema_add_prop(s, "model", "string", "Model override");
        static const char* const k_efforts[] = {"auto", "minimal", "low", "medium", "high", "xhigh"};
        ai_schema_add_prop_enum(s, "reasoning_effort", "Effort", k_efforts, 6);
        ai_schema_add_prop(s, "background", "boolean", "Async (def true)");
        ai_schema_add_prop(s, "fork_context", "boolean", "Inherit context");
        ai_schema_add_prop(s, "cwd", "string", "Subdir");
        ai_schema_add_prop(s, "tools", "string", "Tool CSV");
        static const char* const k_iso_s[] = {"none", "worktree"};
        ai_schema_add_prop_enum(s, "isolation", "Git worktree", k_iso_s, 2);
        ai_tool_t t = {
            .name = "spawn_agent",
            .description = "Spawn async subagent; collect via wait_agent, close via close_agent.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_spawn_agent,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "agent_id", "string", "Subagent ID (e.g. sa_1)");
        ai_schema_add_prop(s, "message", "string", "Follow-up or steer prompt");
        ai_schema_add_prop(s, "interrupt", "boolean", "Cancel current turn first");
        ai_schema_add_prop(s, "wait", "boolean", "Wait for completion (default true)");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Timeout ms (100..300000, default 120000)");
        ai_schema_add_required(s, "message");
        ai_tool_t t = {
            .name = "send_to_agent",
            .description = "Send a follow-up turn or mid-turn steer to a subagent.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_send_to_agent,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "id", "string", "Target subagent ID (e.g. sa_1)");
        ai_schema_add_prop(s, "agent_id", "string", "Alias for id");
        ai_schema_add_prop(s, "message", "string", "Message or prompt to deliver to the agent");
        ai_schema_add_prop(s, "interrupt", "boolean", "If running, cancel current turn first before starting the new message");
        ai_schema_add_prop(s, "wait", "boolean", "Wait for turn completion (default false)");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Wait timeout in ms (default 120000, range 100..300000)");
        ai_schema_add_required(s, "message");
        ai_tool_t t = {
            .name = "send_input",
            .description = "Codex alias for send_to_agent: deliver input to a running or idle subagent (async by default, supports interrupt=true).",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .alias_only = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_send_input,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "agent_id", "string", "Single subagent ID");
        csilk_json_t* props = csilk_json_get(s, "properties");
        csilk_json_t* ids_prop = csilk_json_object();
        csilk_json_add_string(ids_prop, "type", "array");
        csilk_json_add_string(ids_prop, "description", "Subagent IDs (omit for all)");
        csilk_json_t* ids_item = csilk_json_object();
        csilk_json_add_string(ids_item, "type", "string");
        csilk_json_add_object(ids_prop, "items", ids_item);
        csilk_json_add_object(props, "agent_ids", ids_prop);
        ai_schema_add_prop(s, "wait_all", "boolean", "Wait all (true, default) or first (false)");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Timeout ms (100..300000, default 120000)");
        ai_tool_t t = {
            .name = "wait_agent",
            .description = "Wait for spawned subagent(s) and return summaries.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_wait_agent,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "agent_id", "string", "Optional single subagent ID to wait on");
        ai_schema_add_prop(s, "id", "string", "Alias for agent_id");
        csilk_json_t* props = csilk_json_get(s, "properties");
        csilk_json_t* ids_prop = csilk_json_object();
        csilk_json_add_string(ids_prop, "type", "array");
        csilk_json_add_string(ids_prop, "description", "Optional array of subagent IDs to wait on (omit to wait on all)");
        csilk_json_t* ids_item = csilk_json_object();
        csilk_json_add_string(ids_item, "type", "string");
        csilk_json_add_object(ids_prop, "items", ids_item);
        csilk_json_add_object(props, "ids", ids_prop);
        csilk_json_t* ids2_prop = csilk_json_object();
        csilk_json_add_string(ids2_prop, "type", "array");
        csilk_json_add_string(ids2_prop, "description", "Alias for ids");
        csilk_json_t* ids2_item = csilk_json_object();
        csilk_json_add_string(ids2_item, "type", "string");
        csilk_json_add_object(ids2_prop, "items", ids2_item);
        csilk_json_add_object(props, "agent_ids", ids2_prop);
        ai_schema_add_prop(s, "wait_all", "boolean", "Wait for all target agents (true) or first completion (false); default true");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Wait timeout in ms (default 120000, range 100..300000)");
        ai_tool_t t = {
            .name = "wait",
            .description = "Codex alias for wait_agent: wait for one or more spawned subagents to finish.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .alias_only = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_wait_agent,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "id", "string", "Subagent ID to resume");
        ai_schema_add_prop(s, "message", "string", "Optional follow-up message");
        ai_schema_add_prop(s, "wait", "boolean", "Wait for completion (default true)");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Timeout ms (100..300000, default 120000)");
        ai_tool_t t = {
            .name = "resume_agent",
            .description = "Resume a closed subagent with retained history.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_resume_agent,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "csv_path", "string", "Relative input CSV path");
        ai_schema_add_prop(s, "instruction", "string", "Prompt template with {col} placeholders");
        ai_schema_add_prop(s, "id_column", "string", "Row ID column");
        ai_schema_add_prop(s, "output_csv_path", "string", "Output CSV path");
        ai_schema_add_prop(s, "role", "string", "Role preset (default 'default')");
        static const char* const k_csv_modes[] = {"read-only", "workspace-write"};
        ai_schema_add_prop_enum(s, "mode", "Sandbox (default read-only)", k_csv_modes, 2);
        ai_schema_add_prop(s, "max_concurrency", "integer", "Max parallel (default 4)");
        ai_schema_add_prop(s, "max_runtime_seconds", "integer", "Runtime cap s (5..300)");
        ai_schema_add_prop(s, "max_items", "integer", "Max rows (default 32, max 64)");
        ai_schema_add_required(s, "csv_path");
        ai_schema_add_required(s, "instruction");
        ai_tool_t t = {
            .name = "spawn_agents_on_csv",
            .description = "Fan out subagents over CSV rows using {column} templating.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_spawn_agents_on_csv,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "include_defs", "boolean", "Include role defs (default false)");
        ai_tool_t t = {
            .name = "list_agents",
            .description = "List active/recent subagents, limits, and optional role defs.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_list_agents,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "agent_id", "string", "Subagent ID or 'all'");
        ai_schema_add_prop(s, "cancel_only", "boolean", "Cancel without removing (default false)");
        ai_tool_t t = {
            .name = "close_agent",
            .description = "Cancel or close subagent (or 'all').",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_close_agent,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        csilk_json_t* props = csilk_json_get(s, "properties");
        csilk_json_t* qs_prop = csilk_json_object();
        csilk_json_add_string(qs_prop, "type", "array");
        csilk_json_add_string(qs_prop, "description", "1-3 clarifying questions");
        csilk_json_t* q_schema = ai_schema_create_object();
        ai_schema_add_prop(q_schema, "id", "string", "ID (default q1..q3)");
        ai_schema_add_prop(q_schema, "header", "string", "Short label");
        ai_schema_add_prop(q_schema, "question", "string", "Question text");
        csilk_json_t* q_props = csilk_json_get(q_schema, "properties");
        csilk_json_t* opts_prop = csilk_json_object();
        csilk_json_add_string(opts_prop, "type", "array");
        csilk_json_add_string(opts_prop, "description", "Suggested choices");
        csilk_json_t* opt_schema = ai_schema_create_object();
        ai_schema_add_prop(opt_schema, "label", "string", "Choice label");
        ai_schema_add_prop(opt_schema, "description", "string", "Brief note");
        ai_schema_add_required(opt_schema, "label");
        csilk_json_add_object(opts_prop, "items", opt_schema);
        csilk_json_add_object(q_props, "options", opts_prop);
        ai_schema_add_required(q_schema, "question");
        csilk_json_add_object(qs_prop, "items", q_schema);
        csilk_json_add_object(props, "questions", qs_prop);
        ai_schema_add_required(s, "questions");
        ai_tool_t t = {
            .name = "request_user_input",
            .description = "Ask 1-3 short clarifying questions with optional choices.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_request_user_input,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "server", "string", "MCP server filter");
        ai_tool_t t = {
            .name = "list_mcp_resources",
            .description = "List resources from enabled local MCP servers.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_list_mcp_resources,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "server", "string", "MCP server filter");
        ai_tool_t t = {
            .name = "list_mcp_resource_templates",
            .description = "List URI templates from enabled local MCP servers.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_list_mcp_resource_templates,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "server", "string", "MCP server name");
        ai_schema_add_prop(s, "uri", "string", "Resource URI");
        ai_schema_add_required(s, "server");
        ai_schema_add_required(s, "uri");
        ai_tool_t t = {
            .name = "read_mcp_resource",
            .description = "Read a local MCP resource by URI.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_read_mcp_resource,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "content", "string", "Concise durable fact/preference");
        static const char* const k_scopes[] = {"workspace", "global"};
        ai_schema_add_prop_enum(s, "scope", "workspace (default) or global", k_scopes, 2);
        ai_schema_add_prop(s, "category", "string", "Category label");
        ai_schema_add_prop(s, "pinned", "boolean", "Pin in context (default false)");
        ai_schema_add_required(s, "content");
        ai_tool_t t = {
            .name = "save_memory",
            .description = "Save a durable preference/fact to local memory.",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_save_memory,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "include_global", "boolean", "Include global (default true)");
        ai_tool_t t = {
            .name = "list_memories",
            .description = "List saved local memories.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_list_memories,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "id", "string", "Memory ID (e.g. mem_1234abcd)");
        ai_schema_add_required(s, "id");
        ai_tool_t t = {
            .name = "forget_memory",
            .description = "Delete a local memory entry by ID.",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_forget_memory,
        };
        ai_tool_register(&t);
    }
}
