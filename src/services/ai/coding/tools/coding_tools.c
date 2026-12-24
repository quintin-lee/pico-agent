#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/tools/schema.h"

#include <string.h>

/* -------------------------------------------------------------------------- */
/* Registration                                                               */
/* -------------------------------------------------------------------------- */

bool
coding_tool_is_shell_oneshot_family(const char* tool_name)
{
    if (!tool_name || !tool_name[0]) {
        return false;
    }
    return strcmp(tool_name, "shell_exec") == 0 ||
           strcmp(tool_name, "shell_command") == 0;
}

bool
coding_tool_is_shell_exec_family(const char* tool_name)
{
    if (!tool_name || !tool_name[0]) {
        return false;
    }
    return strcmp(tool_name, "shell_exec") == 0 ||
           strcmp(tool_name, "shell_command") == 0 ||
           strcmp(tool_name, "exec_command") == 0 ||
           strcmp(tool_name, "shell_start") == 0;
}

bool
coding_tool_is_shell_poll_family(const char* tool_name)
{
    if (!tool_name || !tool_name[0]) {
        return false;
    }
    return strcmp(tool_name, "shell_poll") == 0 ||
           strcmp(tool_name, "write_stdin") == 0;
}

bool
ai_tool_coding_is_coding_tool(const char* tool_name)
{
    if (!tool_name || !tool_name[0]) {
        return false;
    }
    return strcmp(tool_name, "read_file") == 0 || strcmp(tool_name, "list_dir") == 0 ||
           strcmp(tool_name, "search_files") == 0 || strcmp(tool_name, "find_files") == 0 ||
           strcmp(tool_name, "file_outline") == 0 ||
           strcmp(tool_name, "lsp_query") == 0 ||
           strcmp(tool_name, "apply_patch") == 0 || strcmp(tool_name, "shell_exec") == 0 ||
           strcmp(tool_name, "shell_command") == 0 || strcmp(tool_name, "exec_command") == 0 ||
           strcmp(tool_name, "write_stdin") == 0 ||
           strcmp(tool_name, "run_checks") == 0 ||
           strcmp(tool_name, "shell_start") == 0 || strcmp(tool_name, "shell_poll") == 0 ||
           strcmp(tool_name, "shell_stop") == 0 || strcmp(tool_name, "view_image") == 0 ||
           strcmp(tool_name, "delegate_task") == 0 || strcmp(tool_name, "spawn_agent") == 0 ||
           strcmp(tool_name, "send_to_agent") == 0 || strcmp(tool_name, "send_input") == 0 ||
           strcmp(tool_name, "wait_agent") == 0 || strcmp(tool_name, "wait") == 0 ||
           strcmp(tool_name, "list_agents") == 0 || strcmp(tool_name, "close_agent") == 0 ||
           strcmp(tool_name, "resume_agent") == 0 || strcmp(tool_name, "spawn_agents_on_csv") == 0 ||
           strcmp(tool_name, "update_plan") == 0 ||
           strcmp(tool_name, "request_user_input") == 0 ||
           strcmp(tool_name, "list_mcp_resources") == 0 ||
           strcmp(tool_name, "list_mcp_resource_templates") == 0 ||
           strcmp(tool_name, "read_mcp_resource") == 0 ||
           strcmp(tool_name, "save_memory") == 0 ||
           strcmp(tool_name, "list_memories") == 0 ||
           strcmp(tool_name, "forget_memory") == 0;
}

void
ai_tool_coding_register_all(void)
{
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "path", "string", "File path");
        ai_schema_add_prop(s, "start_line", "integer", "1-based start (def 1)");
        ai_schema_add_prop(s, "end_line", "integer", "1-based end (def +400, max 2000)");
        ai_schema_add_prop(s, "limit", "integer", "Max lines (def 400, max 2000)");
        static const char* const k_read_modes[] = {"slice", "indentation"};
        ai_schema_add_prop_enum(s, "mode", "Read mode", k_read_modes, 2);
        {
            csilk_json_t* rprops = csilk_json_get(s, "properties");
            csilk_json_t* ind_s = ai_schema_create_object();
            ai_schema_add_prop(ind_s, "anchor_line", "integer", "Anchor line");
            ai_schema_add_prop(ind_s, "max_levels", "integer", "Levels (0=all)");
            ai_schema_add_prop(ind_s, "include_siblings", "boolean", "Siblings");
            ai_schema_add_prop(ind_s, "include_header", "boolean", "Leading docs (def true)");
            ai_schema_add_prop(ind_s, "max_lines", "integer", "Max lines (def 200)");
            csilk_json_add_object(rprops, "indentation", ind_s);

            csilk_json_t* ranges_prop = csilk_json_object();
            csilk_json_add_string(ranges_prop, "type", "array");
            csilk_json_add_string(ranges_prop, "description", "[start,end] slices (max 16)");
            csilk_json_t* pair_schema = csilk_json_object();
            csilk_json_add_string(pair_schema, "type", "array");
            csilk_json_t* pair_item = csilk_json_object();
            csilk_json_add_string(pair_item, "type", "integer");
            csilk_json_add_object(pair_schema, "items", pair_item);
            csilk_json_add_object(ranges_prop, "items", pair_schema);
            csilk_json_add_object(rprops, "ranges", ranges_prop);
        }
        ai_schema_add_required(s, "path");
        ai_tool_t t = {
            .name = "read_file",
            .description = "Read numbered lines or multi-range slices via `ranges`.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_read_file,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "path", "string", "Relative dir (default .)");
        ai_schema_add_prop(s, "max_depth", "integer", "Depth 1..4 (default 2)");
        ai_schema_add_prop(s, "max_entries", "integer", "Max entries (default 150)");
        ai_schema_add_prop(s, "offset", "integer", "1-based offset (default 1)");
        ai_tool_t t = {
            .name = "list_dir",
            .description = "List directory entries (skips .git/node_modules/build).",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_list_dir,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        csilk_json_t* s_props = csilk_json_get(s, "properties");
        ai_schema_add_prop(s, "pattern", "string", "Text or regex pattern");
        ai_schema_add_prop(s, "path", "string", "Dir or file (default .)");
        csilk_json_t* paths_prop = csilk_json_object();
        csilk_json_add_string(paths_prop, "type", "array");
        csilk_json_add_string(paths_prop, "description", "1..20 relative dirs/files to search");
        csilk_json_t* paths_item = csilk_json_object();
        csilk_json_add_string(paths_item, "type", "string");
        csilk_json_add_object(paths_prop, "items", paths_item);
        csilk_json_add_object(s_props, "paths", paths_prop);
        ai_schema_add_prop(s, "glob", "string", "Glob filter, e.g. *.c");
        ai_schema_add_prop(s, "case_insensitive", "boolean", "Ignore case");
        ai_schema_add_prop(s, "literal", "boolean", "Fixed literal string");
        ai_schema_add_prop(s, "multiline", "boolean", "Multiline regex");
        static const char* const k_out_modes[] = {"content", "files_with_matches", "count"};
        ai_schema_add_prop_enum(s, "output_mode", "content (default), files_with_matches, or count", k_out_modes, 3);
        ai_schema_add_prop(s, "context_lines", "integer", "Context lines (0..5)");
        ai_schema_add_prop(s, "max_results", "integer", "Max matches (default 50)");
        ai_schema_add_prop(s, "offset", "integer", "Matches to skip (default 0)");
        static const char* const k_sort_modes[] = {"path", "mtime"};
        ai_schema_add_prop_enum(s, "sort_by", "path (default) or mtime", k_sort_modes, 2);
        ai_schema_add_required(s, "pattern");
        ai_tool_t t = {
            .name = "search_files",
            .description = "Search text/regex across workspace files. Truncated output spills to spill_path.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_search_files,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "pattern", "string", "Glob (e.g. *.c) or substring (default *)");
        ai_schema_add_prop(s, "path", "string", "Subdir (default .)");
        ai_schema_add_prop(s, "max_results", "integer", "Max paths (default 100, max 500)");
        ai_schema_add_prop(s, "include_hidden", "boolean", "Include dotfiles (still skips .git/node_modules)");
        static const char* const k_fsort_modes[] = {"path", "mtime"};
        ai_schema_add_prop_enum(s, "sort_by", "path (default) or mtime", k_fsort_modes, 2);
        ai_tool_t t = {
            .name = "find_files",
            .description = "Find files by glob or substring (skips .git/node_modules/build/target/dist).",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_find_files,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        csilk_json_t* props = csilk_json_get(s, "properties");
        csilk_json_t* paths_prop = csilk_json_object();
        csilk_json_add_string(paths_prop, "type", "array");
        csilk_json_add_string(paths_prop, "description", "1..20 relative file paths");
        csilk_json_t* path_item = csilk_json_object();
        csilk_json_add_string(path_item, "type", "string");
        csilk_json_add_object(paths_prop, "items", path_item);
        csilk_json_add_object(props, "paths", paths_prop);
        ai_schema_add_prop(s, "path", "string", "Single-file shorthand");
        ai_schema_add_prop(s, "max_symbols", "integer", "Max symbols/file (default 120, max 400)");
        ai_tool_t t = {
            .name = "file_outline",
            .description = "Extract symbol/section line ranges for 1..20 files (C/C++, JS/TS/Vue/Svelte, Py, Go, Rust, MD, JSON).",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_file_outline,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        static const char* const k_lsp_actions[] = {
            "definition", "declaration", "implementation", "references",
            "hover", "symbols", "diagnostics", "call_hierarchy"
        };
        ai_schema_add_prop_enum(s, "action", "LSP action", k_lsp_actions, 8);
        ai_schema_add_prop(s, "path", "string", "File path");
        ai_schema_add_prop(s, "language", "string", "Lang id");
        ai_schema_add_prop(s, "line", "integer", "1-based line");
        ai_schema_add_prop(s, "column", "integer", "1-based col");
        ai_schema_add_prop(s, "symbol", "string", "Symbol on line");
        ai_schema_add_prop(s, "query", "string", "WS query");
        static const char* const k_lsp_dirs[] = {"incoming", "outgoing"};
        ai_schema_add_prop_enum(s, "direction", "Call dir", k_lsp_dirs, 2);
        ai_schema_add_prop(s, "max_results", "integer", "Max (def 50)");
        ai_schema_add_prop(s, "offset", "integer", "Skip N");
        ai_schema_add_required(s, "action");
        ai_tool_t t = {
            .name = "lsp_query",
            .description = "Semantic LSP query (1-based line; prefer `symbol` over `column`).",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_lsp_query,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "path", "string", "Target path");
        ai_schema_add_prop(s, "old_text", "string", "Exact text to replace");
        ai_schema_add_prop(s, "new_text", "string", "Replacement/new content");
        ai_schema_add_prop(s, "patch", "string", "Unified diff or *** Begin Patch");
        ai_schema_add_prop(s, "create_if_missing", "boolean", "Create if missing");
        ai_schema_add_prop(s, "replace_all", "boolean", "Replace all");
        ai_schema_add_prop(s, "delete", "boolean", "Delete file");
        ai_schema_add_prop(s, "dry_run", "boolean", "Preview only");
        ai_schema_add_prop(s, "best_effort", "boolean", "Partial multi-file apply");
        ai_schema_add_prop(s, "verify", "string", "Post-edit check cmd");
        ai_schema_add_prop(s, "verify_timeout_ms", "integer", "Verify timeout ms (def 60000)");
        ai_tool_t t = {
            .name = "apply_patch",
            .description = "Atomic file edit/create/move/delete (replace, diff, or Codex patch).",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_MEDIUM,
            .is_mutation = true,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = coding_tool_exec_apply_patch,
        };
        ai_tool_register(&t);
    }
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
        ai_schema_add_prop(s, "path", "string", "PNG/JPEG/GIF/WEBP path");
        ai_schema_add_prop(s, "prompt", "string", "Focus question");
        ai_schema_add_required(s, "path");
        ai_tool_t t = {
            .name = "view_image",
            .description = "Inspect a local image with the Vision model.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_view_image,
        };
        ai_tool_register(&t);
    }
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
