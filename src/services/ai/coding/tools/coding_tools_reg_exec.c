#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/tools/coding_tools_reg_priv.h"
#include "services/ai/tools/schema.h"
#include "cli/session/coding_session_store.h"

#include <string.h>

static char*
coding_tool_exec_recall(const ai_tool_t* tool,
                        const ai_tool_context_t* ctx,
                        const csilk_json_t* args)
{
    (void)tool;
    (void)ctx;
    const char* query = args ? csilk_json_get_string(args, "query") : NULL;
    if (!query || !query[0]) {
        return strdup("{\"ok\":false,\"error\":\"query is required\"}");
    }
    int64_t limit_i = args ? csilk_json_get_int(args, "limit") : 0;
    int     limit = (limit_i > 0) ? (int)limit_i : 8;
    if (limit > 50) {
        limit = 50;
    }
    csilk_json_t* rows = pico_cli_session_search(query, limit);
    csilk_json_t* out = csilk_json_object();
    if (!out) {
        if (rows) {
            csilk_json_free(rows);
        }
        return strdup("{\"ok\":false,\"error\":\"out of memory\"}");
    }
    csilk_json_add_bool(out, "ok", true);
    csilk_json_add_array(out, "results", rows ? rows : csilk_json_array());
    size_t len = 0;
    char*  s = csilk_json_serialize(out, &len);
    csilk_json_free(out);
    return s ? s : strdup("{\"ok\":false,\"error\":\"serialize failed\"}");
}

void
coding_tools_priv_register_exec_and_plan(void)
{
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "command", "string", "Command for /bin/sh -c");
        ai_schema_add_prop(s, "cwd", "string", "Relative working dir");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Timeout ms (default 30000, max 300000)");
        ai_schema_add_prop(s, "allow_network", "boolean", "Allow network (default false)");
        ai_schema_add_prop(s, "justification", "string", "Reason shown on approval prompt");
        static const char* const k_sp_modes[] = {"use_default", "require_escalated"};
        ai_schema_add_prop_enum(s, "sandbox_permissions", "Request unsandboxed approval", k_sp_modes, 2);
        ai_schema_add_required(s, "command");
        ai_tool_t t = {
            .name = "shell_exec",
            .description = "Run a shell command in sandbox; returns stdout/stderr/exit_code.",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_HIGH,
            .is_mutation = true,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_shell_exec,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "command", "string", "Shell command to run");
        ai_schema_add_prop(s, "cmd", "string", "Alias for command");
        ai_schema_add_prop(s, "workdir", "string", "Working directory relative to workspace root");
        ai_schema_add_prop(s, "cwd", "string", "Alias for workdir");
        ai_schema_add_prop(s, "login", "boolean", "Run shell as a login shell (-lc)");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Command timeout in ms (default 30000, max 300000)");
        ai_schema_add_prop(s, "allow_network", "boolean", "Allow network access inside sandbox (default false)");
        ai_schema_add_prop(s, "justification", "string", "Optional short explanation shown during approval prompt");
        static const char* const k_sc_modes[] = {"use_default", "require_escalated"};
        ai_schema_add_prop_enum(s, "sandbox_permissions", "Request escalated unsandboxed execution with approval", k_sc_modes, 2);
        ai_tool_t t = {
            .name = "shell_command",
            .description = "Codex-compatible alias for shell_exec. Executes a shell command inside the sandbox and returns stdout/stderr/exit_code.",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_HIGH,
            .is_mutation = true,
            .is_coding_tool = true,
            .alias_only = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_shell_command,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "cmd", "string", "Command");
        ai_schema_add_prop(s, "workdir", "string", "Working dir");
        ai_schema_add_prop(s, "shell", "string", "Shell path");
        ai_schema_add_prop(s, "login", "boolean", "Use -lc");
        ai_schema_add_prop(s, "tty", "boolean", "Use PTY");
        ai_schema_add_prop(s, "cols", "integer", "PTY cols (def 120)");
        ai_schema_add_prop(s, "rows", "integer", "PTY rows (def 24)");
        ai_schema_add_prop(s, "yield_time_ms", "integer", "Wait ms (def 10000)");
        ai_schema_add_prop(s, "max_output_tokens", "integer", "Max output tok");
        ai_schema_add_prop(s, "allow_network", "boolean", "Allow network");
        ai_schema_add_prop(s, "justification", "string", "Approval reason");
        static const char* const k_ec_modes[] = {"use_default", "require_escalated"};
        ai_schema_add_prop_enum(s, "sandbox_permissions", "Escalation mode", k_ec_modes, 2);
        ai_tool_t t = {
            .name = "exec_command",
            .description = "Run cmd in sandbox session; returns output or live session_id/proc_id.",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_HIGH,
            .is_mutation = true,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_exec_command,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "session_id", "integer", "session_id from exec_command");
        ai_schema_add_prop(s, "chars", "string", "Stdin text (empty to poll)");
        ai_schema_add_prop(s, "yield_time_ms", "integer", "Wait ms (default 1000, max 60000)");
        ai_schema_add_prop(s, "cols", "integer", "PTY cols resize");
        ai_schema_add_prop(s, "rows", "integer", "PTY rows resize");
        ai_schema_add_prop(s, "max_output_tokens", "integer", "Approx output cap (~4 B/tok)");
        ai_tool_t t = {
            .name = "write_stdin",
            .description = "Send stdin to or poll output from an active exec_command session.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_write_stdin,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        csilk_json_t* props = csilk_json_get(s, "properties");
        csilk_json_t* cmds_prop = csilk_json_object();
        csilk_json_add_string(cmds_prop, "type", "array");
        csilk_json_add_string(cmds_prop, "description", "1..12 independent commands");
        csilk_json_t* item_s = ai_schema_create_object();
        ai_schema_add_prop(item_s, "name", "string", "Check label");
        ai_schema_add_prop(item_s, "command", "string", "Shell command");
        ai_schema_add_prop(item_s, "cwd", "string", "Relative working dir");
        ai_schema_add_prop(item_s, "timeout_ms", "integer", "Timeout ms (max 180000)");
        ai_schema_add_required(item_s, "command");
        csilk_json_add_object(cmds_prop, "items", item_s);
        csilk_json_add_object(props, "commands", cmds_prop);
        ai_schema_add_prop(s, "concurrency", "integer", "Max parallel (1..8, default 4)");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Default timeout ms (default 60000, max 180000)");
        static const char* const k_rc_modes[] = {"compact", "full"};
        ai_schema_add_prop_enum(s, "output_mode", "compact (default) or full", k_rc_modes, 2);
        ai_schema_add_prop(s, "allow_network", "boolean", "Allow network");
        ai_schema_add_prop(s, "justification", "string", "Reason shown on approval prompt");
        ai_schema_add_required(s, "commands");
        ai_tool_t t = {
            .name = "run_checks",
            .description = "Run 1..12 independent shell checks in parallel (compact: 1-line PASS, full failures).",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_HIGH,
            .is_mutation = true,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_run_checks,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "explanation", "string", "Brief note");
        csilk_json_t* props = csilk_json_get(s, "properties");
        csilk_json_t* plan_prop = csilk_json_object();
        csilk_json_add_string(plan_prop, "type", "array");
        csilk_json_add_string(plan_prop, "description", "Ordered plan steps");
        csilk_json_t* item_schema = ai_schema_create_object();
        ai_schema_add_prop(item_schema, "step", "string", "Step text");
        static const char* const k_statuses[] = {"pending", "in_progress", "completed"};
        ai_schema_add_prop_enum(item_schema, "status", "Step status", k_statuses, 3);
        ai_schema_add_required(item_schema, "step");
        ai_schema_add_required(item_schema, "status");
        csilk_json_add_object(plan_prop, "items", item_schema);
        csilk_json_add_object(props, "plan", plan_prop);
        ai_schema_add_required(s, "plan");
        ai_tool_t t = {
            .name = "update_plan",
            .description = "Update the multi-step task plan.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_update_plan,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "title", "string", "Concise finding title");
        ai_schema_add_prop(s, "body", "string", "Evidence, impact and reproduction details");
        ai_schema_add_prop(s, "priority", "string", "Severity: P0 most severe .. P3 lowest (case-insensitive)");
        ai_schema_add_prop(s, "confidence", "number", "Confidence in 0.0..=1.0");
        ai_schema_add_prop(s, "file_path", "string", "File path the finding is anchored to");
        ai_schema_add_prop(s, "line_start", "integer", "Start line (1-based)");
        ai_schema_add_prop(s, "line_end", "integer", "Optional end line (defaults to line_start)");
        ai_schema_add_prop(s, "suggestion", "string", "Required remediation suggestion");
        ai_schema_add_prop(s, "suggested_code", "string", "Optional pure replacement code, no Markdown fences");
        ai_schema_add_required(s, "title");
        ai_schema_add_required(s, "body");
        ai_schema_add_required(s, "priority");
        ai_schema_add_required(s, "confidence");
        ai_schema_add_required(s, "file_path");
        ai_schema_add_required(s, "line_start");
        ai_schema_add_required(s, "suggestion");
        ai_tool_t t = {
            .name = "report_finding",
            .description = "Record one structured review finding. Call once per distinct real issue; P0 is most severe, P3 lowest. Always anchor to file_path and concrete line numbers; provide a suggestion and optional clean replacement suggested_code without Markdown fences. Recording only; does not modify files.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_report_finding,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "command", "string", "Long-running shell command to start in the background");
        ai_schema_add_prop(s, "cwd", "string", "Working directory relative to workspace root");
        ai_schema_add_prop(s, "workdir", "string", "Alias for cwd");
        ai_schema_add_prop(s, "allow_network", "boolean", "Allow network access inside sandbox (default false)");
        ai_schema_add_prop(s, "justification", "string", "Optional short explanation shown during approval prompt");
        static const char* const k_sp_start_modes[] = {"use_default", "require_escalated"};
        ai_schema_add_prop_enum(s, "sandbox_permissions", "Request escalated unsandboxed execution with approval", k_sp_start_modes, 2);
        ai_schema_add_prop(s, "tty", "boolean", "Allocate a pseudo-terminal (PTY) for interactive commands/REPLs (default false)");
        ai_schema_add_prop(s, "cols", "integer", "PTY column width (20..500, default 120)");
        ai_schema_add_prop(s, "rows", "integer", "PTY row height (5..200, default 24)");
        ai_schema_add_prop(s, "wait_ms", "integer", "Initial wait for output in ms (default 500, max 10000)");
        ai_schema_add_prop(s, "yield_time_ms", "integer", "Alias for wait_ms");
        ai_schema_add_required(s, "command");
        ai_tool_t t = {
            .name = "shell_start",
            .description = "Start a managed background shell process inside the sandbox and return its proc_id.",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_HIGH,
            .is_mutation = true,
            .is_coding_tool = true,
            .alias_only = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_shell_start,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "proc_id", "string", "Background process id returned by shell_start");
        ai_schema_add_prop(s, "stdin_data", "string", "Optional text to write to the process stdin");
        ai_schema_add_prop(s, "chars", "string", "Alias for stdin_data");
        ai_schema_add_prop(s, "wait_ms", "integer", "How long to wait for new output in ms (default 500, max 10000)");
        ai_schema_add_prop(s, "yield_time_ms", "integer", "Alias for wait_ms");
        ai_schema_add_required(s, "proc_id");
        ai_tool_t t = {
            .name = "shell_poll",
            .description = "Poll new output from a background shell process, optionally sending stdin_data.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .alias_only = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_shell_poll,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "proc_id", "string", "proc_id from exec_command/shell_start");
        static const char* const k_sig_modes[] = {"TERM", "INT", "KILL"};
        ai_schema_add_prop_enum(s, "signal", "Signal (default TERM)", k_sig_modes, 3);
        ai_schema_add_required(s, "proc_id");
        ai_tool_t t = {
            .name = "shell_stop",
            .description = "Terminate a background exec_command/shell process by proc_id.",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_MEDIUM,
            .is_mutation = true,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_shell_stop,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "query", "string", "Search your past session messages (substring).");
        ai_schema_add_prop(s, "limit", "integer", "Max results (default 8, max 50)");
        ai_schema_add_required(s, "query");
        ai_tool_t t = {
            .name = "recall",
            .description = "Search past session messages by content (FTS5 trigram).",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_recall,
        };
        ai_tool_register(&t);
    }
}
