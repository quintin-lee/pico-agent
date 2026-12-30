#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/tools/coding_tools_reg_priv.h"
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
    return strcmp(tool_name, "read_file") == 0 || strcmp(tool_name, "read_artifact") == 0 ||
           strcmp(tool_name, "list_dir") == 0 ||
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
           strcmp(tool_name, "report_finding") == 0 ||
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
        ai_schema_add_prop(s, "path", "string", "File");
        {
            csilk_json_t* rprops = csilk_json_get(s, "properties");
            csilk_json_t* paths_prop = csilk_json_object();
            csilk_json_add_string(paths_prop, "type", "array");
            csilk_json_add_string(paths_prop, "description", "1..12 paths");
            csilk_json_t* path_item = csilk_json_object();
            csilk_json_add_string(path_item, "type", "string");
            csilk_json_add_object(paths_prop, "items", path_item);
            csilk_json_add_object(rprops, "paths", paths_prop);
        }
        ai_schema_add_prop(s, "start_line", "integer", "Start (def 1)");
        ai_schema_add_prop(s, "end_line", "integer", "End (+600,<=2000)");
        ai_schema_add_prop(s, "limit", "integer", "Max lines (def 600)");
        static const char* const k_read_modes[] = {"slice", "indentation"};
        ai_schema_add_prop_enum(s, "mode", "Mode", k_read_modes, 2);
        {
            csilk_json_t* rprops = csilk_json_get(s, "properties");
            csilk_json_t* ind_s = ai_schema_create_object();
            ai_schema_add_prop(ind_s, "anchor_line", "integer", "Anchor");
            ai_schema_add_prop(ind_s, "max_levels", "integer", "Levels");
            ai_schema_add_prop(ind_s, "include_siblings", "boolean", "Siblings");
            ai_schema_add_prop(ind_s, "include_header", "boolean", "Docs (def true)");
            ai_schema_add_prop(ind_s, "max_lines", "integer", "Max (def 200)");
            csilk_json_add_object(rprops, "indentation", ind_s);

            csilk_json_t* ranges_prop = csilk_json_object();
            csilk_json_add_string(ranges_prop, "type", "array");
            csilk_json_add_string(ranges_prop, "description", "[s,e] (<=16)");
            csilk_json_t* pair_schema = csilk_json_object();
            csilk_json_add_string(pair_schema, "type", "array");
            csilk_json_t* pair_item = csilk_json_object();
            csilk_json_add_string(pair_item, "type", "integer");
            csilk_json_add_object(pair_schema, "items", pair_item);
            csilk_json_add_object(ranges_prop, "items", pair_schema);
            csilk_json_add_object(rprops, "ranges", ranges_prop);
        }
        ai_tool_t t = {
            .name = "read_file",
            .description = "Read lines (path or batch paths) or ranges; resume via next_start_line.",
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
        ai_schema_add_prop(s, "id", "string", "Artifact id from preview");
        ai_schema_add_prop(s, "offset", "integer", "Byte offset");
        ai_schema_add_prop(s, "max_bytes", "integer", "Max bytes (<=524288)");
        ai_tool_t t = {
            .name = "read_artifact",
            .description = "Read stored tool-output artifact by id.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = coding_tool_exec_read_artifact,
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
        ai_schema_add_prop(s, "symbol", "string", "Symbol on line (preferred)");
        ai_schema_add_prop(s, "query", "string", "WS query");
        static const char* const k_lsp_dirs[] = {"incoming", "outgoing"};
        ai_schema_add_prop_enum(s, "direction", "Call dir", k_lsp_dirs, 2);
        ai_schema_add_prop(s, "max_results", "integer", "Max (def 50)");
        ai_schema_add_prop(s, "offset", "integer", "Skip N");
        ai_schema_add_required(s, "action");
        ai_tool_t t = {
            .name = "lsp_query",
            .description = "Proactive semantic code intelligence via LSP; prefer over grep for symbols/call chains. Actions: definition, declaration, implementation, references, hover, symbols, diagnostics, call_hierarchy. Position actions need path + 1-based line (optional symbol); symbols/diagnostics need path or language. Fall back on available:false.",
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
    coding_tools_priv_register_exec_and_plan();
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
    coding_tools_priv_register_agents_and_ext();
}
