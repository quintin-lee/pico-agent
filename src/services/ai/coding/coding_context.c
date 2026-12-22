#include "services/ai/coding/coding_context.h"
#include "services/ai/coding/coding_sandbox.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>

#define CODING_AGENTS_MD_MAX_BYTES 12288

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} strbuf_t;

static void
sb_append_n(strbuf_t* sb, const char* s, size_t n)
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
sb_append(strbuf_t* sb, const char* s)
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
    "You are a local software engineering agent operating inside the user's workspace.\n"
    "- Inspect relevant files with `read_file`, `list_dir`, `find_files`, and `search_files` before editing.\n"
    "- Use `update_plan` to track multi-step work and keep step statuses current.\n"
    "- Honor any `[REFERENCED FILES]` section attached from user `@path` mentions.\n"
    "- Prefer `apply_patch` for targeted, atomic edits (supports exact replacement, unified diff, single-file delete, or Codex multi-file `*** Begin Patch` format) instead of rewriting files via shell.\n"
    "- Use `shell_exec` to run builds, tests, git commands, and verification; after edits, run the relevant build/test checks and iterate if they fail.\n"
    "- If sandbox_mode is `read-only`, stay in analysis/planning mode and do not attempt file mutations.\n"
    "- Respect the configured sandbox mode and approval policy.\n"
    "- Never fabricate tool outputs, file contents, or test results; report exact outcomes.\n"
    "- Keep changes minimal, clean, and well-verified, and conclude with a concise summary of changed files and verification results.\n";

char*
coding_build_workspace_prompt(const char*          workspace_root,
                              ai_sandbox_mode_t    sandbox_mode,
                              ai_approval_policy_t approval_policy)
{
    if (!workspace_root || !workspace_root[0]) {
        return NULL;
    }
    strbuf_t sb = {0};
    char     line[512];

    struct utsname uts;
    const char*    os_str = "linux";
    const char*    arch_str = "unknown";
    if (uname(&uts) == 0) {
        os_str = uts.sysname;
        arch_str = uts.machine;
    }

    sb_append(&sb, "\n\n[WORKSPACE CONTEXT]\n");
    snprintf(line,
             sizeof(line),
             "- workspace_root: %s\n- sandbox_mode: %s\n- approval_policy: %s\n- platform: %s (%s)\n",
             workspace_root,
             ai_sandbox_mode_to_string(sandbox_mode),
             ai_approval_policy_to_string(approval_policy),
             os_str,
             arch_str);
    sb_append(&sb, line);

    char* branch = NULL;
    char* status = NULL;
    coding_get_git_diff(workspace_root, &branch, &status, NULL);
    if (branch && branch[0]) {
        snprintf(line, sizeof(line), "- git_branch: %s\n", branch);
        sb_append(&sb, line);
    }
    if (status && status[0]) {
        sb_append(&sb, "- git_status:\n");
        sb_append(&sb, status);
        sb_append(&sb, "\n");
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
        while ((ent = readdir(dir)) != NULL && shown < 40) {
            if (should_skip_entry(ent->d_name)) {
                continue;
            }
            if (shown > 0) {
                sb_append(&sb, ", ");
            }
            sb_append(&sb, ent->d_name);
            shown++;
        }
        closedir(dir);
        sb_append(&sb, "\n");
    }

    static const char* const k_instruction_files[] = {"AGENTS.md", "CLAUDE.md"};
    for (size_t i = 0; i < sizeof(k_instruction_files) / sizeof(k_instruction_files[0]); i++) {
        char path[4352];
        snprintf(path, sizeof(path), "%s/%s", workspace_root, k_instruction_files[i]);
        struct stat st;
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            char* content = read_file_capped(path, CODING_AGENTS_MD_MAX_BYTES);
            if (content && content[0]) {
                snprintf(line, sizeof(line), "\n[PROJECT %s]\n", k_instruction_files[i]);
                sb_append(&sb, line);
                sb_append(&sb, content);
                if (st.st_size > (off_t)CODING_AGENTS_MD_MAX_BYTES) {
                    sb_append(&sb, "\n... (truncated)\n");
                }
                free(content);
                break;
            }
            free(content);
        }
    }

    sb_append(&sb, k_coding_instructions);
    return sb.data;
}

char*
coding_build_remote_workspace_prompt(const char*          workspace_root,
                                     ai_sandbox_mode_t    sandbox_mode,
                                     ai_approval_policy_t approval_policy,
                                     const char*          runner_context)
{
    strbuf_t sb = {0};
    char     line[512];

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
