#include "services/ai/coding/context/coding_git_intent.h"

#include "csilk/csilk.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define GIT_INTENT_MAX_TOKENS 96
#define GIT_INTENT_TOKEN_CAP  512

typedef struct {
    char   tokens[GIT_INTENT_MAX_TOKENS][GIT_INTENT_TOKEN_CAP];
    size_t count;
} intent_tokens_t;

static bool
is_segment_sep(char c)
{
    return c == ';' || c == '\n' || c == '&' || c == '|';
}

static void
tokenize_segment(const char* seg, size_t len, intent_tokens_t* out)
{
    out->count = 0;
    size_t i = 0;
    while (i < len && out->count < GIT_INTENT_MAX_TOKENS) {
        while (i < len && isspace((unsigned char)seg[i])) {
            i++;
        }
        if (i >= len) {
            break;
        }
        char   quote = 0;
        size_t pos = 0;
        char*  dst = out->tokens[out->count];
        while (i < len) {
            char c = seg[i];
            if (quote) {
                if (c == quote) {
                    quote = 0;
                    i++;
                    continue;
                }
                if (quote == '"' && c == '\\' && i + 1 < len) {
                    i++;
                    c = seg[i];
                }
                if (pos + 1 < GIT_INTENT_TOKEN_CAP) {
                    dst[pos++] = c;
                }
                i++;
                continue;
            }
            if (c == '\'' || c == '"') {
                quote = c;
                i++;
                continue;
            }
            if (c == '\\' && i + 1 < len) {
                i++;
                c = seg[i];
                if (pos + 1 < GIT_INTENT_TOKEN_CAP) {
                    dst[pos++] = c;
                }
                i++;
                continue;
            }
            if (isspace((unsigned char)c)) {
                break;
            }
            if (pos + 1 < GIT_INTENT_TOKEN_CAP) {
                dst[pos++] = c;
            }
            i++;
        }
        dst[pos] = '\0';
        if (pos > 0) {
            out->count++;
        }
    }
}

static bool
is_git_token(const char* tok)
{
    if (!tok || !tok[0]) {
        return false;
    }
    const char* base = tok;
    for (const char* p = tok; *p; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }
    return strcasecmp(base, "git") == 0 || strcasecmp(base, "git.exe") == 0;
}

static bool
git_global_opt_takes_value(const char* opt)
{
    static const char* const k_opts[] = {
        "-C", "-c", "--git-dir", "--work-tree", "--namespace", "--exec-path",
        "--config-env", "--super-prefix"};
    for (size_t i = 0; i < sizeof(k_opts) / sizeof(k_opts[0]); i++) {
        if (strcmp(opt, k_opts[i]) == 0) {
            return true;
        }
    }
    return false;
}

static coding_git_intent_t
classify_subcommand(const char* sub)
{
    if (!sub || !sub[0]) {
        return CODING_GIT_INTENT_NONE;
    }
    static const char* const k_remote[] = {
        "push", "pull", "fetch", "clone", "remote", "submodule", "ls-remote"};
    static const char* const k_refs[] = {
        "commit", "merge", "rebase", "reset", "cherry-pick", "revert", "am", "branch",
        "checkout", "switch", "tag", "worktree", "update-ref", "symbolic-ref",
        "filter-branch", "reflog", "notes", "replace", "gc", "prune"};
    static const char* const k_worktree[] = {
        "add", "rm", "mv", "clean", "apply", "stash", "restore", "checkout-index",
        "read-tree", "sparse-checkout"};
    for (size_t i = 0; i < sizeof(k_remote) / sizeof(k_remote[0]); i++) {
        if (strcasecmp(sub, k_remote[i]) == 0) {
            return CODING_GIT_INTENT_REMOTE;
        }
    }
    for (size_t i = 0; i < sizeof(k_refs) / sizeof(k_refs[0]); i++) {
        if (strcasecmp(sub, k_refs[i]) == 0) {
            return CODING_GIT_INTENT_REFS;
        }
    }
    for (size_t i = 0; i < sizeof(k_worktree) / sizeof(k_worktree[0]); i++) {
        if (strcasecmp(sub, k_worktree[i]) == 0) {
            return CODING_GIT_INTENT_WORKTREE_OR_INDEX;
        }
    }
    return CODING_GIT_INTENT_NONE;
}

static coding_git_intent_t
classify_segment(const char* seg, size_t len)
{
    intent_tokens_t toks;
    tokenize_segment(seg, len, &toks);
    for (size_t i = 0; i < toks.count; i++) {
        if (!is_git_token(toks.tokens[i])) {
            continue;
        }
        size_t j = i + 1;
        while (j < toks.count) {
            const char* t = toks.tokens[j];
            if (t[0] == '-') {
                j += (git_global_opt_takes_value(t) && j + 1 < toks.count) ? 2 : 1;
                continue;
            }
            return classify_subcommand(t);
        }
        return CODING_GIT_INTENT_NONE;
    }
    return CODING_GIT_INTENT_NONE;
}

coding_git_intent_t
coding_git_intent_classify(const char* command)
{
    if (!command || !command[0]) {
        return CODING_GIT_INTENT_NONE;
    }
    coding_git_intent_t best = CODING_GIT_INTENT_NONE;
    char   quote = 0;
    size_t start = 0;
    size_t len = strlen(command);
    for (size_t i = 0; i <= len; i++) {
        char c = (i < len) ? command[i] : ';';
        if (i < len && quote) {
            if (quote == '"' && c == '\\' && i + 1 < len) {
                i++;
                continue;
            }
            if (c == quote) {
                quote = 0;
            }
            continue;
        }
        if (i < len && (c == '\'' || c == '"')) {
            quote = c;
            continue;
        }
        if (i < len && c == '\\' && i + 1 < len) {
            i++;
            continue;
        }
        if (i < len && !is_segment_sep(c)) {
            continue;
        }
        if (i > start) {
            coding_git_intent_t seg_intent = classify_segment(command + start, i - start);
            if (seg_intent > best) {
                best = seg_intent;
                if (best == CODING_GIT_INTENT_REMOTE) {
                    return best;
                }
            }
        }
        start = i + 1;
    }
    return best;
}

bool
coding_git_intent_needs_fetch(coding_git_intent_t intent)
{
    return intent == CODING_GIT_INTENT_REFS || intent == CODING_GIT_INTENT_REMOTE;
}

const char*
coding_git_intent_name(coding_git_intent_t intent)
{
    switch (intent) {
    case CODING_GIT_INTENT_WORKTREE_OR_INDEX:
        return "worktree";
    case CODING_GIT_INTENT_REFS:
        return "refs";
    case CODING_GIT_INTENT_REMOTE:
        return "remote";
    case CODING_GIT_INTENT_NONE:
    default:
        return "none";
    }
}

bool
coding_git_intent_shell_call(const char*                  call_id,
                             const char*                  tool_name,
                             const char*                  args_json,
                             coding_git_intent_pending_t* out)
{
    if (!out && !tool_name) {
        return false;
    }
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (!tool_name || !args_json || !args_json[0]) {
        return false;
    }
    bool is_shell = strcmp(tool_name, "shell_exec") == 0 ||
                    strcmp(tool_name, "shell_command") == 0 ||
                    strcmp(tool_name, "exec_command") == 0;
    if (!is_shell) {
        return false;
    }
    csilk_json_t* obj = csilk_json_parse(args_json);
    if (!obj || !csilk_json_is_object(obj)) {
        csilk_json_free(obj);
        return false;
    }
    const char* command = csilk_json_get_string(obj, "command");
    if (!command || !command[0]) {
        command = csilk_json_get_string(obj, "cmd");
    }
    if (!command || !command[0]) {
        csilk_json_free(obj);
        return false;
    }
    if (!out) {
        csilk_json_free(obj);
        return true;
    }
    snprintf(out->call_id, sizeof(out->call_id), "%s", call_id ? call_id : "");
    snprintf(out->command, sizeof(out->command), "%s", command);
    out->intent = coding_git_intent_classify(out->command);
    csilk_json_free(obj);
    return out->intent != CODING_GIT_INTENT_NONE;
}

bool
coding_git_intent_shell_result_related(const char* tool_name)
{
    if (!tool_name) {
        return false;
    }
    return strcmp(tool_name, "shell_exec") == 0 ||
           strcmp(tool_name, "shell_command") == 0 ||
           strcmp(tool_name, "exec_command") == 0 ||
           strcmp(tool_name, "write_stdin") == 0 ||
           strcmp(tool_name, "shell_poll") == 0;
}

bool
coding_git_intent_result_running(const char* result_json)
{
    if (!result_json || !result_json[0]) {
        return false;
    }
    csilk_json_t* obj = csilk_json_parse(result_json);
    if (!obj || !csilk_json_is_object(obj)) {
        csilk_json_free(obj);
        return false;
    }
    bool running = csilk_json_as_bool(csilk_json_get(obj, "running"), false);
    csilk_json_free(obj);
    return running;
}
