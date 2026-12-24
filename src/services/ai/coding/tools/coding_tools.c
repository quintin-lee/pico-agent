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
        ai_schema_add_prop(s, "path", "string", "File path relative to workspace root");
        ai_schema_add_prop(s, "start_line", "integer", "1-based start line (default 1)");
        ai_schema_add_prop(s, "end_line", "integer", "1-based inclusive end line (optional; default reads 400 lines, up to 2000 lines per call)");
        ai_schema_add_prop(s, "offset", "integer", "Alias for start_line (1-based line offset)");
        ai_schema_add_prop(s, "limit", "integer", "Optional maximum number of lines to read from start_line/offset (default 400, max 2000)");
        static const char* const k_read_modes[] = {"slice", "indentation"};
        ai_schema_add_prop_enum(s, "mode", "Read mode: 'slice' (default) or 'indentation' block extraction", k_read_modes, 2);
        {
            csilk_json_t* rprops = csilk_json_get(s, "properties");
            csilk_json_t* ind_s = ai_schema_create_object();
            ai_schema_add_prop(ind_s, "anchor_line", "integer", "1-based anchor line inside the target block");
            ai_schema_add_prop(ind_s, "max_levels", "integer", "Enclosing indent levels to expand upward (0 = unlimited)");
            ai_schema_add_prop(ind_s, "include_siblings", "boolean", "Include sibling blocks at the target indent level");
            ai_schema_add_prop(ind_s, "include_header", "boolean", "Include contiguous leading doc comments/attributes (default true)");
            ai_schema_add_prop(ind_s, "max_lines", "integer", "Maximum lines returned in indentation mode (default 200)");
            csilk_json_add_object(rprops, "indentation", ind_s);

            csilk_json_t* ranges_prop = csilk_json_object();
            csilk_json_add_string(ranges_prop, "type", "array");
            csilk_json_add_string(ranges_prop, "description", "Optional list of [start_line, end_line] 1-based inclusive slices to read in one call (max 16)");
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
            .description = "Read a text file in the workspace with 1-based line numbers (default 400 lines, max 2000 lines per call). Supports multi-range slices via `ranges: [[s1,e1],[s2,e2]]`. For large files, prefer file_outline first.",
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
        ai_schema_add_prop(s, "path", "string", "Directory path relative to workspace root (default .)");
        ai_schema_add_prop(s, "max_depth", "integer", "Traversal depth 1..4 (default 2)");
        ai_schema_add_prop(s, "depth", "integer", "Alias for max_depth");
        ai_schema_add_prop(s, "max_entries", "integer", "Maximum entries to return (default 150)");
        ai_schema_add_prop(s, "limit", "integer", "Alias for max_entries");
        ai_schema_add_prop(s, "offset", "integer", "1-based entry offset for pagination (default 1)");
        ai_tool_t t = {
            .name = "list_dir",
            .description = "List files and subdirectories in the workspace, skipping .git/node_modules/build.",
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
        ai_schema_add_prop(s, "pattern", "string", "Search pattern (regex supported when rg is available)");
        ai_schema_add_prop(s, "path", "string", "Subdirectory or file to search (default .)");
        ai_schema_add_prop(s, "glob", "string", "Optional ripgrep glob filter, e.g. *.c");
        ai_schema_add_prop(s, "case_insensitive", "boolean", "Case-insensitive matching");
        ai_schema_add_prop(s, "literal", "boolean", "Treat pattern as a fixed literal string (rg -F)");
        ai_schema_add_prop(s, "files_only", "boolean", "Return matching file paths only (alias for output_mode='files_with_matches')");
        ai_schema_add_prop(s, "multiline", "boolean", "Enable multiline regex matching across line breaks (rg -U --multiline-dotall)");
        static const char* const k_out_modes[] = {"content", "files_with_matches", "count"};
        ai_schema_add_prop_enum(s, "output_mode", "Output mode: 'content' (default), 'files_with_matches', or 'count'", k_out_modes, 3);
        ai_schema_add_prop(s, "context_lines", "integer", "Context lines before/after match (0..5)");
        ai_schema_add_prop(s, "max_results", "integer", "Maximum matches to return (default 50)");
        ai_schema_add_prop(s, "offset", "integer", "Number of initial matches to skip (default 0)");
        static const char* const k_sort_modes[] = {"path", "mtime"};
        ai_schema_add_prop_enum(s, "sort_by", "Sort order: 'path' (default) or 'mtime' (newest first)", k_sort_modes, 2);
        ai_schema_add_required(s, "pattern");
        ai_tool_t t = {
            .name = "search_files",
            .description = "Search for text or regex patterns across files in the workspace. Prefer output_mode='files_with_matches' or 'count' for broad scans; truncated results spill to spill_path.",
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
        ai_schema_add_prop(s, "pattern", "string", "Glob pattern (e.g. *.c) or case-insensitive substring (default *)");
        ai_schema_add_prop(s, "path", "string", "Subdirectory to search (default .)");
        ai_schema_add_prop(s, "max_results", "integer", "Maximum file paths to return (default 100, max 500)");
        ai_schema_add_prop(s, "include_hidden", "boolean", "Include hidden dotfiles/dirs (still skips .git/node_modules)");
        static const char* const k_fsort_modes[] = {"path", "mtime"};
        ai_schema_add_prop_enum(s, "sort_by", "Sort order: 'path' (default) or 'mtime' (newest first)", k_fsort_modes, 2);
        ai_tool_t t = {
            .name = "find_files",
            .description = "Find files in the workspace by glob pattern or substring, skipping .git/node_modules/build/target/dist.",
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
        csilk_json_add_string(paths_prop, "description", "Array of 1..20 relative file paths to outline");
        csilk_json_t* path_item = csilk_json_object();
        csilk_json_add_string(path_item, "type", "string");
        csilk_json_add_object(paths_prop, "items", path_item);
        csilk_json_add_object(props, "paths", paths_prop);
        ai_schema_add_prop(s, "path", "string", "Optional single file path shorthand");
        ai_schema_add_prop(s, "max_symbols", "integer", "Maximum symbols per file (default 120, max 400)");
        ai_tool_t t = {
            .name = "file_outline",
            .description = "Extract fast symbol/section line-range outlines for 1..20 files (C/C++/H, JS/TS/Vue/Svelte, Python, Go, Rust, Markdown, JSON) before ranged read_file calls.",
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
        ai_schema_add_prop(s, "path", "string", "Target file path relative to workspace root (optional for *** Begin Patch multi-file patches)");
        ai_schema_add_prop(s, "old_text", "string", "Exact existing text to replace (must be unique unless replace_all=true)");
        ai_schema_add_prop(s, "new_text", "string", "Replacement text (or full content when create_if_missing=true)");
        ai_schema_add_prop(s, "patch", "string", "Unified diff patch (@@ hunks) or Codex multi-file *** Begin Patch / *** End Patch");
        ai_schema_add_prop(s, "create_if_missing", "boolean", "Allow creating a new file when old_text is omitted");
        ai_schema_add_prop(s, "replace_all", "boolean", "Replace all occurrences of old_text");
        ai_schema_add_prop(s, "delete", "boolean", "Delete the single target file specified by path");
        ai_schema_add_prop(s, "dry_run", "boolean", "Validate and return diff preview without modifying files on disk");
        ai_schema_add_prop(s, "best_effort", "boolean", "For multi-file *** Begin Patch: apply valid files and report failed_files instead of rolling back the whole batch");
        ai_schema_add_prop(s, "verify", "string", "Optional shell verification command to run immediately in the sandbox after applying non-dry-run edits");
        ai_schema_add_prop(s, "verify_timeout_ms", "integer", "Timeout in ms for the inline verify command (default 60000, max 180000)");
        ai_tool_t t = {
            .name = "apply_patch",
            .description = "Atomically edit, create, move, or delete workspace files via exact replacement, unified diff, or Codex multi-file patch. Supports optional inline `verify` command and `best_effort` multi-file mode.",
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
        ai_schema_add_prop(s, "command", "string", "Shell command to run via /bin/sh -c");
        ai_schema_add_prop(s, "cwd", "string", "Working directory relative to workspace root");
        ai_schema_add_prop(s, "workdir", "string", "Alias for cwd");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Command timeout in ms (default 30000, max 300000)");
        ai_schema_add_prop(s, "allow_network", "boolean", "Allow network access inside sandbox (default false)");
        ai_schema_add_prop(s, "justification", "string", "Optional short explanation shown during approval prompt");
        static const char* const k_sp_modes[] = {"use_default", "require_escalated"};
        ai_schema_add_prop_enum(s, "sandbox_permissions", "Request escalated unsandboxed execution with approval", k_sp_modes, 2);
        ai_schema_add_required(s, "command");
        ai_tool_t t = {
            .name = "shell_exec",
            .description = "Execute a shell command inside the configured sandbox and return stdout/stderr/exit_code.",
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
            .parallel_safe = false,
            .execute = coding_tool_exec_shell_command,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "cmd", "string", "Shell command to execute in a unified session");
        ai_schema_add_prop(s, "command", "string", "Alias for cmd");
        ai_schema_add_prop(s, "workdir", "string", "Working directory relative to workspace root");
        ai_schema_add_prop(s, "cwd", "string", "Alias for workdir");
        ai_schema_add_prop(s, "shell", "string", "Optional shell binary (e.g. /bin/bash, /bin/sh)");
        ai_schema_add_prop(s, "login", "boolean", "Run shell with -lc (default false)");
        ai_schema_add_prop(s, "tty", "boolean", "Allocate a PTY for interactive commands (default false)");
        ai_schema_add_prop(s, "cols", "integer", "PTY column width (20..500, default 120)");
        ai_schema_add_prop(s, "rows", "integer", "PTY row height (5..200, default 24)");
        ai_schema_add_prop(s, "yield_time_ms", "integer", "Wait up to this many ms for exit or idle output (default 10000, max 60000)");
        ai_schema_add_prop(s, "max_output_tokens", "integer", "Optional approximate max output tokens (~4 bytes/token)");
        ai_schema_add_prop(s, "allow_network", "boolean", "Allow network access inside sandbox (default false)");
        ai_schema_add_prop(s, "justification", "string", "Optional short explanation shown during approval prompt");
        static const char* const k_ec_modes[] = {"use_default", "require_escalated"};
        ai_schema_add_prop_enum(s, "sandbox_permissions", "Request escalated unsandboxed execution with approval", k_ec_modes, 2);
        ai_tool_t t = {
            .name = "exec_command",
            .description = "Unified exec session tool: runs a command inside the sandbox, returns output immediately if it finishes within yield_time_ms, or returns a live session_id for write_stdin.",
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
        ai_schema_add_prop(s, "session_id", "integer", "Unified exec session_id returned by exec_command");
        ai_schema_add_prop(s, "proc_id", "string", "Optional proc_id alias (e.g. bg_1)");
        ai_schema_add_prop(s, "chars", "string", "Characters to write to stdin (omit/empty to poll output)");
        ai_schema_add_prop(s, "stdin_data", "string", "Alias for chars");
        ai_schema_add_prop(s, "yield_time_ms", "integer", "Wait time in ms for output (default 1000, max 60000)");
        ai_schema_add_prop(s, "wait_ms", "integer", "Alias for yield_time_ms");
        ai_schema_add_prop(s, "cols", "integer", "Optional PTY column width resize before polling");
        ai_schema_add_prop(s, "rows", "integer", "Optional PTY row height resize before polling");
        ai_schema_add_prop(s, "max_output_tokens", "integer", "Optional approximate max output tokens (~4 bytes/token)");
        ai_tool_t t = {
            .name = "write_stdin",
            .description = "Write characters to stdin of an active unified exec session (or poll output when chars is empty).",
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
        csilk_json_add_string(cmds_prop, "description", "1..12 independent shell commands to execute concurrently inside the sandbox");
        csilk_json_t* item_s = ai_schema_create_object();
        ai_schema_add_prop(item_s, "name", "string", "Short label for this check");
        ai_schema_add_prop(item_s, "command", "string", "Shell command to run");
        ai_schema_add_prop(item_s, "cwd", "string", "Optional workspace-relative working directory");
        ai_schema_add_prop(item_s, "timeout_ms", "integer", "Per-command timeout in ms (max 180000)");
        ai_schema_add_required(item_s, "command");
        csilk_json_add_object(cmds_prop, "items", item_s);
        csilk_json_add_object(props, "commands", cmds_prop);
        ai_schema_add_prop(s, "concurrency", "integer", "Max concurrent commands (1..8, default 4)");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Default per-command timeout in ms (default 60000, max 180000)");
        static const char* const k_rc_modes[] = {"compact", "full"};
        ai_schema_add_prop_enum(s, "output_mode", "Output verbosity: 'compact' (default, 1-line summary for passing checks) or 'full'", k_rc_modes, 2);
        ai_schema_add_prop(s, "allow_network", "boolean", "Allow network access inside sandbox");
        ai_schema_add_prop(s, "justification", "string", "Optional short explanation shown during approval prompt");
        ai_schema_add_required(s, "commands");
        ai_tool_t t = {
            .name = "run_checks",
            .description = "Run 1..12 independent shell checks concurrently in the sandbox with compact output (1-line PASS summaries, full details only for failures).",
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
        ai_schema_add_prop(s, "explanation", "string", "Optional brief note describing the plan update");
        csilk_json_t* props = csilk_json_get(s, "properties");
        csilk_json_t* plan_prop = csilk_json_object();
        csilk_json_add_string(plan_prop, "type", "array");
        csilk_json_add_string(plan_prop, "description", "Ordered list of plan steps with status");
        csilk_json_t* item_schema = ai_schema_create_object();
        ai_schema_add_prop(item_schema, "step", "string", "Short description of the step");
        static const char* const k_statuses[] = {"pending", "in_progress", "completed"};
        ai_schema_add_prop_enum(item_schema, "status", "Current step status", k_statuses, 3);
        ai_schema_add_required(item_schema, "step");
        ai_schema_add_required(item_schema, "status");
        csilk_json_add_object(plan_prop, "items", item_schema);
        csilk_json_add_object(props, "plan", plan_prop);
        ai_schema_add_required(s, "plan");
        ai_tool_t t = {
            .name = "update_plan",
            .description = "Publish or update a structured multi-step task plan for the user.",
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
            .parallel_safe = false,
            .execute = coding_tool_exec_shell_poll,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "proc_id", "string", "Background process id returned by shell_start");
        static const char* const k_sig_modes[] = {"TERM", "INT", "KILL"};
        ai_schema_add_prop_enum(s, "signal", "Signal to send (default TERM)", k_sig_modes, 3);
        ai_schema_add_required(s, "proc_id");
        ai_tool_t t = {
            .name = "shell_stop",
            .description = "Terminate and reap a managed background shell process.",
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
        ai_schema_add_prop(s, "path", "string", "Path to PNG, JPEG, GIF, or WEBP image file");
        ai_schema_add_prop(s, "prompt", "string", "Optional question or focus for inspecting the image");
        ai_schema_add_required(s, "path");
        ai_tool_t t = {
            .name = "view_image",
            .description = "Inspect a local image file using the configured Vision-capable model.",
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
        ai_schema_add_prop(s, "task", "string", "Clear, self-contained sub-task prompt for the bounded subagent");
        static const char* const k_modes[] = {"read-only", "workspace-write"};
        ai_schema_add_prop_enum(s, "mode", "Sandbox mode (default read-only)", k_modes, 2);
        ai_schema_add_prop(s, "max_turns", "integer", "Maximum iterations for the subagent (default 10, max 30)");
        ai_schema_add_prop(s, "model", "string", "Optional model override for the subagent");
        ai_schema_add_prop(s, "role", "string", "Subagent role preset ('auto' or omit to auto-infer from task, or default, explorer, reviewer, worker, custom agent name)");
        static const char* const k_efforts[] = {"auto", "low", "medium", "high"};
        ai_schema_add_prop_enum(s, "reasoning_effort", "Optional reasoning effort override", k_efforts, 4);
        ai_schema_add_prop(s, "background", "boolean", "Run asynchronously in background (default false)");
        ai_schema_add_prop(s, "fork_context", "boolean", "Inherit recent parent conversation context (default false)");
        ai_schema_add_prop(s, "cwd", "string", "Optional workspace-relative subdirectory for the subagent");
        static const char* const k_iso_d[] = {"none", "worktree"};
        ai_schema_add_prop_enum(s, "isolation", "Optional isolation mode ('worktree' creates an isolated detached git worktree)", k_iso_d, 2);
        ai_schema_add_required(s, "task");
        ai_tool_t t = {
            .name = "delegate_task",
            .description = "Delegate a bounded sub-task to a nested coding agent (proactively use for broad exploration, code/security review, or custom specialist tasks; omit role or pass 'auto' to auto-infer).",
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
        ai_schema_add_prop(s, "task", "string", "Clear, self-contained sub-task prompt");
        ai_schema_add_prop(s, "message", "string", "Alias for task (Codex compatibility)");
        ai_schema_add_prop(s, "role", "string", "Subagent role preset ('auto' or omit to auto-infer from task, or default, explorer, reviewer, worker, custom agent name)");
        ai_schema_add_prop(s, "agent_type", "string", "Alias for role (Codex compatibility)");
        ai_schema_add_prop(s, "nickname", "string", "Optional display label for the spawned subagent");
        static const char* const k_modes[] = {"read-only", "workspace-write"};
        ai_schema_add_prop_enum(s, "mode", "Sandbox mode (default from role or read-only)", k_modes, 2);
        ai_schema_add_prop(s, "max_turns", "integer", "Maximum iterations per turn (default 10, max 30)");
        ai_schema_add_prop(s, "model", "string", "Optional model override");
        static const char* const k_efforts[] = {"auto", "minimal", "low", "medium", "high", "xhigh"};
        ai_schema_add_prop_enum(s, "reasoning_effort", "Optional reasoning effort override", k_efforts, 6);
        ai_schema_add_prop(s, "background", "boolean", "Run asynchronously in background (default true)");
        ai_schema_add_prop(s, "fork_context", "boolean", "Inherit recent parent conversation context (default false)");
        ai_schema_add_prop(s, "cwd", "string", "Optional workspace-relative subdirectory");
        ai_schema_add_prop(s, "tools", "string", "Optional comma-separated tool allowlist override");
        static const char* const k_iso_s[] = {"none", "worktree"};
        ai_schema_add_prop_enum(s, "isolation", "Optional isolation mode ('worktree' creates an isolated detached git worktree)", k_iso_s, 2);
        ai_tool_t t = {
            .name = "spawn_agent",
            .description = "Spawn a managed subagent (async by default). Proactively spawn in parallel for independent exploration, review, or multi-part tracks; omit role or pass 'auto' to auto-infer. Collect via wait_agent and close via close_agent.",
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
        ai_schema_add_prop(s, "agent_id", "string", "Target subagent ID (e.g. sa_1)");
        ai_schema_add_prop(s, "id", "string", "Alias for agent_id");
        ai_schema_add_prop(s, "message", "string", "Follow-up prompt (or mid-turn steer if running)");
        ai_schema_add_prop(s, "interrupt", "boolean", "If running, cancel current turn first before starting the new prompt");
        ai_schema_add_prop(s, "wait", "boolean", "Wait for turn completion (default true)");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Wait timeout in ms (default 120000, range 100..300000)");
        ai_schema_add_required(s, "message");
        ai_tool_t t = {
            .name = "send_to_agent",
            .description = "Send a follow-up turn to an existing subagent, or steer/interrupt it mid-turn if it is currently running.",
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
            .parallel_safe = false,
            .execute = coding_tool_exec_send_input,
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
        csilk_json_add_object(props, "agent_ids", ids_prop);
        csilk_json_t* ids2_prop = csilk_json_object();
        csilk_json_add_string(ids2_prop, "type", "array");
        csilk_json_add_string(ids2_prop, "description", "Alias for agent_ids");
        csilk_json_t* ids2_item = csilk_json_object();
        csilk_json_add_string(ids2_item, "type", "string");
        csilk_json_add_object(ids2_prop, "items", ids2_item);
        csilk_json_add_object(props, "ids", ids2_prop);
        ai_schema_add_prop(s, "wait_all", "boolean", "Wait for all target agents (true) or first completion (false); default true");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Wait timeout in ms (default 120000, range 100..300000)");
        ai_tool_t t = {
            .name = "wait_agent",
            .description = "Wait for one or more spawned subagents to finish and return their summaries.",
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
            .parallel_safe = true,
            .execute = coding_tool_exec_wait_agent,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "id", "string", "Closed or active subagent ID to resume");
        ai_schema_add_prop(s, "agent_id", "string", "Alias for id");
        ai_schema_add_prop(s, "message", "string", "Optional follow-up message to send immediately after resuming");
        ai_schema_add_prop(s, "wait", "boolean", "When message is provided, wait for completion (default true)");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Wait timeout in ms (default 120000, range 100..300000)");
        ai_tool_t t = {
            .name = "resume_agent",
            .description = "Resume a previously closed subagent with its retained conversation history and optionally send a follow-up message.",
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
        ai_schema_add_prop(s, "csv_path", "string", "Workspace-relative path to input RFC-4180 CSV file");
        ai_schema_add_prop(s, "instruction", "string", "Prompt template with {column_name} placeholders for each CSV row");
        ai_schema_add_prop(s, "id_column", "string", "Optional CSV column used as row identifier");
        ai_schema_add_prop(s, "output_csv_path", "string", "Optional workspace-relative path to write results CSV");
        ai_schema_add_prop(s, "role", "string", "Subagent role preset (default 'default')");
        ai_schema_add_prop(s, "agent_type", "string", "Alias for role");
        static const char* const k_csv_modes[] = {"read-only", "workspace-write"};
        ai_schema_add_prop_enum(s, "mode", "Sandbox mode (default read-only)", k_csv_modes, 2);
        ai_schema_add_prop(s, "max_concurrency", "integer", "Maximum parallel workers (default 4, clamped to subagent limit)");
        ai_schema_add_prop(s, "max_runtime_seconds", "integer", "Maximum total runtime in seconds (default from config, range 5..300)");
        ai_schema_add_prop(s, "max_items", "integer", "Maximum CSV rows to process (default 32, max 64)");
        ai_schema_add_required(s, "csv_path");
        ai_schema_add_required(s, "instruction");
        ai_tool_t t = {
            .name = "spawn_agents_on_csv",
            .description = "Fan out bounded parallel subagents over rows of a CSV file using {column} prompt templating and optionally write results to output_csv_path.",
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
        ai_schema_add_prop(s, "include_defs", "boolean", "Include available built-in and custom agent definitions (default false)");
        ai_tool_t t = {
            .name = "list_agents",
            .description = "List active and recent subagents along with configured limits and optional agent definitions.",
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
        ai_schema_add_prop(s, "agent_id", "string", "Target subagent ID or 'all'");
        ai_schema_add_prop(s, "id", "string", "Alias for agent_id");
        ai_schema_add_prop(s, "cancel_only", "boolean", "Cancel without removing slot (default false)");
        ai_tool_t t = {
            .name = "close_agent",
            .description = "Cancel or close a managed subagent (or 'all') and release its resources.",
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
        csilk_json_add_string(qs_prop, "description", "1 to 3 short clarifying questions for the user");
        csilk_json_t* q_schema = ai_schema_create_object();
        ai_schema_add_prop(q_schema, "id", "string", "Short identifier (default q1..q3)");
        ai_schema_add_prop(q_schema, "header", "string", "Short label shown above the question");
        ai_schema_add_prop(q_schema, "question", "string", "Question text to ask the user");
        csilk_json_t* q_props = csilk_json_get(q_schema, "properties");
        csilk_json_t* opts_prop = csilk_json_object();
        csilk_json_add_string(opts_prop, "type", "array");
        csilk_json_add_string(opts_prop, "description", "Optional suggested choices");
        csilk_json_t* opt_schema = ai_schema_create_object();
        ai_schema_add_prop(opt_schema, "label", "string", "Concise choice label");
        ai_schema_add_prop(opt_schema, "description", "string", "Brief tradeoff or explanation");
        ai_schema_add_required(opt_schema, "label");
        csilk_json_add_object(opts_prop, "items", opt_schema);
        csilk_json_add_object(q_props, "options", opts_prop);
        ai_schema_add_required(q_schema, "question");
        csilk_json_add_object(qs_prop, "items", q_schema);
        csilk_json_add_object(props, "questions", qs_prop);
        ai_schema_add_required(s, "questions");
        ai_tool_t t = {
            .name = "request_user_input",
            .description = "Ask the user 1-3 short clarifying questions (with optional choices) when interactive input is needed.",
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
        ai_schema_add_prop(s, "server", "string", "Optional local MCP server name filter");
        ai_tool_t t = {
            .name = "list_mcp_resources",
            .description = "List resources exposed by enabled local MCP servers.",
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
        ai_schema_add_prop(s, "server", "string", "Optional local MCP server name filter");
        ai_tool_t t = {
            .name = "list_mcp_resource_templates",
            .description = "List URI resource templates exposed by enabled local MCP servers.",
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
        ai_schema_add_prop(s, "server", "string", "Local MCP server name");
        ai_schema_add_prop(s, "uri", "string", "Resource URI to read");
        ai_schema_add_required(s, "server");
        ai_schema_add_required(s, "uri");
        ai_tool_t t = {
            .name = "read_mcp_resource",
            .description = "Read a resource by URI from a named local MCP server.",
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
        ai_schema_add_prop(s, "content", "string", "Concise durable fact, preference, or repo convention to remember across sessions");
        static const char* const k_scopes[] = {"workspace", "global"};
        ai_schema_add_prop_enum(s, "scope", "Memory scope (default 'workspace')", k_scopes, 2);
        ai_schema_add_prop(s, "category", "string", "Short category label (e.g. build, style, preference, workflow)");
        ai_schema_add_prop(s, "pinned", "boolean", "Pin memory so it is prioritized in context (default false)");
        ai_schema_add_required(s, "content");
        ai_tool_t t = {
            .name = "save_memory",
            .description = "Save a concise durable preference or repo fact to local user memory (~/.pico-agent/memories/).",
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
        ai_schema_add_prop(s, "include_global", "boolean", "Include global memories alongside workspace ones (default true)");
        ai_tool_t t = {
            .name = "list_memories",
            .description = "List saved local cross-session memories for this workspace and globally.",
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
        ai_schema_add_prop(s, "id", "string", "Memory entry ID to delete (e.g. mem_1234abcd)");
        ai_schema_add_required(s, "id");
        ai_tool_t t = {
            .name = "forget_memory",
            .description = "Delete a previously saved local memory entry by ID.",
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
