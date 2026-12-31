#include "services/ai/coding/context/coding_context_priv.h"
#include "common/utf8.h"
#include "services/ai/coding/context/coding_memories.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} ctx_strbuf_t;

static void
sb_append_n(ctx_strbuf_t* sb, const char* s, size_t n)
{
    if (!sb || !s || n == 0) {
        return;
    }
    if (sb->len + n + 1 > sb->cap) {
        size_t ncap = sb->cap == 0 ? 4096 : sb->cap * 2;
        while (ncap < sb->len + n + 1) {
            ncap *= 2;
        }
        char* nb = (char*)realloc(sb->data, ncap);
        if (!nb) {
            return;
        }
        sb->data = nb;
        sb->cap = ncap;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void
sb_append(ctx_strbuf_t* sb, const char* s)
{
    if (s) {
        sb_append_n(sb, s, strlen(s));
    }
}

static char*
read_file_capped(const char* path, size_t max_bytes)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    char* buf = (char*)malloc(max_bytes + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = fread(buf, 1, max_bytes, fp);
    fclose(fp);
    n = pico_utf8_trim_incomplete(buf, n);
    buf[n] = '\0';
    return buf;
}

static bool
should_skip_entry(const char* name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strcmp(name, ".git") == 0 ||
           strcmp(name, "node_modules") == 0 || strcmp(name, "build") == 0 ||
           strcmp(name, "target") == 0 || strcmp(name, ".cache") == 0;
}

static void
trim_trailing_ws(char* s)
{
    if (!s) {
        return;
    }
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' ||
                       s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
}

int
coding_get_git_diff(const char* workspace_root,
                    char**      out_branch,
                    char**      out_status,
                    char**      out_diff)
{
    if (out_branch) {
        *out_branch = strdup("");
    }
    if (out_status) {
        *out_status = strdup("");
    }
    if (out_diff) {
        *out_diff = strdup("");
    }
    if (!workspace_root || !workspace_root[0]) {
        return -1;
    }

    coding_shell_result_t res;
    if (out_branch) {
        if (coding_shell_run(workspace_root,
                             NULL,
                             "git rev-parse --abbrev-ref HEAD",
                             AI_SANDBOX_READ_ONLY,
                             false,
                             2000,
                             NULL,
                             NULL,
                             NULL,
                             &res) == 0 &&
            res.exit_code == 0 && res.stdout_buf) {
            trim_trailing_ws(res.stdout_buf);
            free(*out_branch);
            *out_branch = strdup(res.stdout_buf);
        }
        coding_shell_result_free(&res);
    }
    if (out_status) {
        if (coding_shell_run(workspace_root,
                             NULL,
                             "git status --short",
                             AI_SANDBOX_READ_ONLY,
                             false,
                             2000,
                             NULL,
                             NULL,
                             NULL,
                             &res) == 0 &&
            res.exit_code == 0 && res.stdout_buf) {
            trim_trailing_ws(res.stdout_buf);
            free(*out_status);
            *out_status = strdup(res.stdout_buf);
        }
        coding_shell_result_free(&res);
    }
    if (out_diff) {
        if (coding_shell_run(workspace_root,
                             NULL,
                             "git diff HEAD",
                             AI_SANDBOX_READ_ONLY,
                             false,
                             4000,
                             NULL,
                             NULL,
                             NULL,
                             &res) == 0 &&
            res.stdout_buf) {
            if (res.exit_code == 0 && res.stdout_buf[0]) {
                free(*out_diff);
                *out_diff = strdup(res.stdout_buf);
            } else {
                coding_shell_result_free(&res);
                if (coding_shell_run(workspace_root,
                                     NULL,
                                     "git diff",
                                     AI_SANDBOX_READ_ONLY,
                                     false,
                                     4000,
                                     NULL,
                                     NULL,
                                     NULL,
                                     &res) == 0 &&
                    res.exit_code == 0 && res.stdout_buf) {
                    free(*out_diff);
                    *out_diff = strdup(res.stdout_buf);
                }
            }
        }
        coding_shell_result_free(&res);
    }
    return 0;
}

static const char* k_coding_instructions =
    "\n\n[CODING AGENT INSTRUCTIONS]\n"
    "You are a local software engineering agent in the user's workspace.\n"
    "- Check `<environment_context>` before calling `list_dir` or `git status`.\n"
    "- Explore with parallel read-only tools, never shell: use `search_files` (with `paths` for multiple targets, `output_mode` to narrow, `context_lines`), `file_outline`, `lsp_query`, `read_file` (`ranges`), `find_files`. No `grep`/`rg`/`sed`/`cat`/`awk` via `shell_exec`.\n"
    "- Proactively use `lsp_query` for code analysis/navigation (C/C++, JS/TS, Go, Rust, Python): `symbols`, `definition`/`declaration`/`implementation`, `references`, `hover`, `call_hierarchy`, `diagnostics`. Prefer LSP over grep for symbol resolution/call chains; pass `path` + 1-based `line` (optional `symbol`) or `language`+`query` for workspace symbols. On `available:false`, fall back to `file_outline`/`search_files`.\n"
    "- Inspect before editing: use `file_outline` and `search_files` (`output_mode: \"files_with_matches\"` or `\"count\"`) before content, then batch parallel read-only calls (`read_file` with `paths` for multiple files or `ranges` for multiple slices).\n"
    "- On truncated output with `log_path` or `spill_path`, read/search that file instead of re-running commands.\n"
    "- Track multi-step work with `update_plan`, but never spend a turn calling `update_plan` alone — pair it with real tool calls.\n"
    "- Honor `[REFERENCED FILES]` from `@path` mentions.\n"
    "- Edit atomically with `apply_patch` (exact replace, diff, delete, or Codex patch) instead of shell rewrites; for single-step edits, pass `verify` on `apply_patch` to combine edit + fast check in one turn.\n"
    "- Use `run_checks` (parallel compact output) for multiple independent checks or `shell_exec` when no edit was bundled; use `exec_command`/`write_stdin` for interactive sessions.\n"
    "- Use `view_image` for screenshots (delegate multi-image/large-context audits to a subagent returning text only).\n"
    "- Respect sandbox mode (`read-only` = no mutations) and approval policy. Never fabricate tool outputs or test results.\n"
    "\n[OUTPUT FORMAT]\n"
    "- Lead with the answer/result; skip greetings, filler, and task restatement.\n"
    "- Avoid narrating obvious steps, raw logs, or large unmodified code dumps.\n"
    "- Use concise bullets/Markdown when helpful; keep simple answers to 1-3 sentences.\n"
    "- For edits, report only changed `path:line`, what changed, and exact verification outcomes.\n"
    "\n[PROGRESS UPDATES]\n"
    "- While working, keep the user informed as you go.\n"
    "- Before starting, give a one-sentence summary of what you are about to do.\n"
    "- After that, do not narrate every step; provide an update only when you discover something, change direction, hit a blocker, or have completed four or five consecutive steps.\n";

char*
coding_build_workspace_prompt(const char*          workspace_root,
                              ai_sandbox_mode_t    sandbox_mode,
                              ai_approval_policy_t approval_policy)
{
    if (!workspace_root || !workspace_root[0]) {
        return NULL;
    }
    ctx_strbuf_t sb = {0};
    char         line[512];

    struct utsname uts;
    const char*    os_str = "linux";
    const char*    arch_str = "unknown";
    if (uname(&uts) == 0) {
        os_str = uts.sysname;
        arch_str = uts.machine;
    }

    sb_append(&sb, "\n\n[WORKSPACE CONTEXT]\n");
    bool net_enabled = (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS) ||
                       coding_sandbox_get_default_network_access();
    const char* sb_backend = "direct";
    if (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS) {
        sb_backend = "danger-full-access";
    } else if (coding_bwrap_available()) {
        sb_backend = "bwrap";
    } else if (coding_landlock_available()) {
        sb_backend = "landlock";
    }
    char date_buf[32] = "unknown";
    {
        time_t    now_t = time(NULL);
        struct tm tm_buf;
        if (localtime_r(&now_t, &tm_buf) != NULL) {
            strftime(date_buf, sizeof(date_buf), "%Y-%m-%d", &tm_buf);
        }
    }
    /* Stable prefix first to maximize provider prompt/KV cache hits */
    snprintf(line,
             sizeof(line),
             "- workspace_root: %s\n- sandbox_mode: %s\n- sandbox_backend: %s\n- sandbox_network_access: %s\n- approval_policy: %s\n- platform: %s (%s)\n",
             workspace_root,
             ai_sandbox_mode_to_string(sandbox_mode),
             sb_backend,
             net_enabled ? "enabled" : "disabled",
             ai_approval_policy_to_string(approval_policy),
             os_str,
             arch_str);
    sb_append(&sb, line);
    if (!net_enabled) {
        sb_append(&sb,
                  "- sandbox_constraints: No network; $HOME/system are read-only. Skip installs/fetches; use local tools.\n");
    }

    char   inst_paths[CODING_MAX_INSTRUCTION_FILES][PATH_MAX];
    size_t inst_count =
        coding_discover_instruction_files(workspace_root, inst_paths, CODING_MAX_INSTRUCTION_FILES);
    size_t budget = coding_context_priv_effective_doc_budget();
    size_t used = 0;
    for (size_t i = 0; i < inst_count && i < CODING_MAX_INSTRUCTION_FILES && used < budget; i++) {
        struct stat st;
        if (stat(inst_paths[i], &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        size_t rem = budget - used;
        char*  content = read_file_capped(inst_paths[i], rem);
        if (content && content[0]) {
            sb_append(&sb, "\n[INSTRUCTIONS: ");
            sb_append(&sb, inst_paths[i]);
            sb_append(&sb, "]\n");
            sb_append(&sb, content);
            used += strlen(content);
            if ((size_t)st.st_size > rem) {
                sb_append(&sb, "\n... (truncated)\n");
            }
            sb_append(&sb, "\n");
        }
        free(content);
    }

    sb_append(&sb, k_coding_instructions);

    char pers[24];
    char verb[16];
    char dev_inst[8192];
    char mod_inst_path[PATH_MAX];
    coding_context_priv_copy_prompt_overrides(pers,
                                              sizeof(pers),
                                              verb,
                                              sizeof(verb),
                                              dev_inst,
                                              sizeof(dev_inst),
                                              mod_inst_path,
                                              sizeof(mod_inst_path));

    if (strcmp(pers, "friendly") == 0) {
        sb_append(&sb,
                  "\n[COMMUNICATION STYLE: friendly]\n"
                  "Warm, clear, brief reasoning; crisp edits.\n");
    } else if (strcmp(pers, "terse") == 0) {
        sb_append(&sb,
                  "\n[COMMUNICATION STYLE: terse]\n"
                  "Code-first, ultra-concise; facts, diffs, and verification only.\n");
    } else if (strcmp(pers, "pragmatic") == 0) {
        sb_append(&sb,
                  "\n[COMMUNICATION STYLE: pragmatic]\n"
                  "Direct and concise; lead with verified outcomes.\n");
    }

    if (strcmp(verb, "low") == 0) {
        sb_append(&sb,
                  "\n[VERBOSITY: low]\n"
                  "Short, direct answers; omit extra prose.\n");
    } else if (strcmp(verb, "medium") == 0) {
        sb_append(&sb,
                  "\n[VERBOSITY: medium]\n"
                  "Balanced key reasoning, changes, and verification.\n");
    } else if (strcmp(verb, "high") == 0) {
        sb_append(&sb,
                  "\n[VERBOSITY: high]\n"
                  "Thorough tradeoffs, edge cases, and verification details.\n");
    }

    if (mod_inst_path[0]) {
        char* extra_inst = read_file_capped(mod_inst_path, 16384);
        if (extra_inst && extra_inst[0]) {
            sb_append(&sb, "\n[MODEL INSTRUCTIONS]\n");
            sb_append(&sb, extra_inst);
            sb_append(&sb, "\n");
        }
        free(extra_inst);
    }
    if (dev_inst[0]) {
        sb_append(&sb, "\n[DEVELOPER INSTRUCTIONS]\n");
        sb_append(&sb, dev_inst);
        sb_append(&sb, "\n");
    }
    if (coding_context_get_plan_mode()) {
        sb_append(&sb, coding_context_plan_mode_prompt());
    }

    bool mem_on = true;
    int  mem_budget = CODING_MEMORY_DEFAULT_MAX_BYTES;
    coding_context_priv_get_memories_config(&mem_on, &mem_budget);
    if (mem_on) {
        char* mem_block = coding_memories_build_prompt(workspace_root, mem_budget);
        if (mem_block && mem_block[0]) {
            sb_append(&sb, mem_block);
        }
        free(mem_block);
    }

    /* Volatile per-turn environment snapshot placed at the end to preserve prefix caching */
    sb_append(&sb, "\n<environment_context>\n");
    snprintf(line, sizeof(line), "- date: %s\n", date_buf);
    sb_append(&sb, line);

    char* branch = NULL;
    char* status = NULL;
    coding_get_git_diff(workspace_root, &branch, &status, NULL);
    if (branch && branch[0]) {
        size_t blen = pico_utf8_prefix_len(branch, 450);
        snprintf(line, sizeof(line), "- git_branch: %.*s\n", (int)blen, branch);
        sb_append(&sb, line);
    }
    if (status && status[0]) {
        sb_append(&sb, "- git_status:\n");
        const char* p = status;
        size_t      shown_lines = 0;
        size_t      shown_bytes = 0;
        size_t      omitted_lines = 0;
        while (*p) {
            const char* nl = strchr(p, '\n');
            size_t      llen = nl ? (size_t)(nl - p) : strlen(p);
            if (shown_lines < 25 && shown_bytes + llen + 1 <= 1500) {
                sb_append_n(&sb, p, llen);
                sb_append_n(&sb, "\n", 1);
                shown_lines++;
                shown_bytes += llen + 1;
            } else {
                omitted_lines++;
            }
            if (!nl) {
                break;
            }
            p = nl + 1;
        }
        if (omitted_lines > 0) {
            snprintf(line, sizeof(line), "... (+%zu more)\n", omitted_lines);
            sb_append(&sb, line);
        }
    } else if (branch && branch[0]) {
        sb_append(&sb, "- git_status: clean\n");
    }
    free(branch);
    free(status);

    DIR* dir = opendir(workspace_root);
    if (dir) {
        sb_append(&sb, "- top_level_entries: ");
        struct dirent* ent;
        int            shown = 0;
        bool           has_more = false;
        while ((ent = readdir(dir)) != NULL) {
            if (should_skip_entry(ent->d_name)) {
                continue;
            }
            if (shown >= 30) {
                has_more = true;
                break;
            }
            if (shown > 0) {
                sb_append(&sb, ", ");
            }
            sb_append(&sb, ent->d_name);
            shown++;
        }
        if (has_more) {
            sb_append(&sb, ", ...");
        }
        closedir(dir);
        sb_append(&sb, "\n");
    }
    sb_append(&sb, "</environment_context>\n");
    return sb.data;
}

char*
coding_build_remote_workspace_prompt(const char*          workspace_root,
                                     ai_sandbox_mode_t    sandbox_mode,
                                     ai_approval_policy_t approval_policy,
                                     const char*          runner_context)
{
    ctx_strbuf_t sb = {0};
    char         line[512];

    sb_append(&sb, "\n\n[REMOTE RUNNER WORKSPACE]\n");
    snprintf(line,
             sizeof(line),
             "- workspace_root: %s\n- sandbox_mode: %s\n- approval_policy: %s\n",
             (workspace_root && workspace_root[0]) ? workspace_root : "(remote)",
             ai_sandbox_mode_to_string(sandbox_mode),
             ai_approval_policy_to_string(approval_policy));
    sb_append(&sb, line);
    sb_append(&sb,
              "All coding tools execute on the user's paired local runner, NOT on the cloud server.\n");
    if (runner_context && runner_context[0]) {
        sb_append(&sb, runner_context);
    } else {
        sb_append(&sb, k_coding_instructions);
    }
    return sb.data;
}
