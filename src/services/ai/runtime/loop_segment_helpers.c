/**
 * @file loop_segment_helpers.c
 * @brief Per-segment helper routines: mid-turn compaction, notices, error/blocker nudges.
 */
#include "services/ai/runtime/loop_segment_internal.h"
#include "services/ai/coding/compact/coding_compact.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int
loop_effective_max_tokens(bool is_openai_driver, int requested_max_tokens)
{
    (void)is_openai_driver;
    return requested_max_tokens > 0 ? requested_max_tokens : 0;
}

int64_t
loop_segment_elapsed_ms(const struct timespec* start_ts)
{
    if (!start_ts) {
        return 0;
    }
    struct timespec now_ts;
    clock_gettime(CLOCK_MONOTONIC, &now_ts);
    return (now_ts.tv_sec - start_ts->tv_sec) * 1000 +
           (now_ts.tv_nsec - start_ts->tv_nsec) / 1000000;
}

static bool
loop_tool_result_is_env_blocker(const char* content)
{
    if (!content || !content[0]) {
        return false;
    }
    return strstr(content, "NewConnectionError") != NULL ||
           strstr(content, "NameResolutionError") != NULL ||
           strstr(content, "Temporary failure in name resolution") != NULL ||
           strstr(content, "Could not resolve host") != NULL ||
           strstr(content, "Network is unreachable") != NULL ||
           strstr(content, "not writable by the current user") != NULL ||
           strstr(content, "externally-managed-environment") != NULL ||
           strstr(content, "No module named pip") != NULL ||
           strstr(content, "cannot perform this operation unless you are root") != NULL ||
           strstr(content, "Read-only file system") != NULL;
}

static bool
loop_tool_result_is_error(const char* content)
{
    if (!content || !content[0]) {
        return false;
    }
    if (strstr(content, "\"error\"") != NULL) {
        return true;
    }
    const char* ec = strstr(content, "\"exit_code\":");
    if (ec) {
        ec += strlen("\"exit_code\":");
        while (*ec == ' ' || *ec == '\t') {
            ec++;
        }
        if (*ec != '0' || isdigit((unsigned char)ec[1])) {
            return true;
        }
    }
    return false;
}

static uint64_t
loop_turn_calls_signature(const csilk_ai_tool_call_t* calls, size_t n_calls)
{
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n_calls; i++) {
        const char* p = calls[i].name ? calls[i].name : "";
        while (*p) {
            h ^= (unsigned char)*p++;
            h *= 1099511628211ULL;
        }
        h ^= 0x1e;
        h *= 1099511628211ULL;
        p = calls[i].arguments ? calls[i].arguments : "";
        while (*p) {
            h ^= (unsigned char)*p++;
            h *= 1099511628211ULL;
        }
        h ^= 0x1f;
        h *= 1099511628211ULL;
    }
    return h;
}

bool
loop_append_user_notice(csilk_ai_message_t** msgs_ptr, size_t* mc_ptr, const char* text)
{
    if (!msgs_ptr || !mc_ptr || !text || !text[0]) {
        return false;
    }
    return loop_append_user_message(msgs_ptr, mc_ptr, text, true);
}

bool
loop_append_user_message(csilk_ai_message_t** msgs_ptr, size_t* mc_ptr, const char* text,
                         bool wrap_notice)
{
    if (!msgs_ptr || !mc_ptr || !text || !text[0]) {
        return false;
    }
    /* Single wrapper point for runtime-injected context (JeikCode's
     * <system-reminder> convention): every runtime notice is wrapped so the
     * model reads it as injected context, never as the user's own words.
     * Real user input (e.g. steer messages) passes wrap_notice=false and is
     * appended verbatim. Text that already carries the tag is not double
     * wrapped. */
    const char* tag = "<runtime-notice>";
    bool        wrapped = wrap_notice && (strncmp(text, tag, strlen(tag)) != 0);
    size_t      tlen = strlen(text);
    size_t      wlen = tlen + (wrapped ? strlen(tag) * 2 + 3 : 0) + 1;
    char*       copy = (char*)malloc(wlen);
    if (!copy) {
        return false;
    }
    if (wrapped) {
        snprintf(copy, wlen, "<runtime-notice>\n%s\n</runtime-notice>", text);
    } else {
        memcpy(copy, text, tlen + 1);
    }
    csilk_ai_message_t* grown =
        (csilk_ai_message_t*)realloc(*msgs_ptr, sizeof(csilk_ai_message_t) * (*mc_ptr + 1));
    if (!grown) {
        free(copy);
        return false;
    }
    *msgs_ptr = grown;
    (*msgs_ptr)[(*mc_ptr)++] = (csilk_ai_message_t){
        .role = "user",
        .content = copy,
        .tool_call_id = NULL,
        .tool_calls = NULL,
        .tool_call_count = 0,
    };
    return true;
}

static bool
loop_tool_is_progress_action(const char* name)
{
    if (!name || !name[0]) {
        return false;
    }
    return strcmp(name, "apply_patch") == 0 ||
           strcmp(name, "shell_exec") == 0 ||
           strcmp(name, "shell_command") == 0 ||
           strcmp(name, "exec_command") == 0 ||
           strcmp(name, "run_checks") == 0 ||
           strcmp(name, "delegate_task") == 0 ||
           strcmp(name, "spawn_agent") == 0 ||
           strcmp(name, "wait_agent") == 0 ||
           strcmp(name, "wait") == 0 ||
           strcmp(name, "request_user_input") == 0 ||
           strcmp(name, "write_stdin") == 0 ||
           strcmp(name, "shell_start") == 0 ||
           strcmp(name, "shell_poll") == 0 ||
           strcmp(name, "shell_stop") == 0;
}

void
loop_segment_handle_post_tool_nudges(ai_runtime_context_t* ctx,
                                     loop_exec_env_t*      env,
                                     loop_segment_state_t* seg,
                                     size_t                asst_idx,
                                     size_t                n_calls,
                                     size_t                mc_before)
{
    size_t appended = (env->mc > mc_before) ? (env->mc - mc_before) : 0;
    if (appended == 0 || loop_is_cancelled(ctx->cancel_token)) {
        return;
    }
    size_t err_cnt = 0;
    bool   saw_patch = false;
    bool   saw_patch_ok = false;
    bool   saw_progress = false;
    bool   saw_env_blocker = false;
    for (size_t k = mc_before; k < env->mc; k++) {
        if (loop_tool_result_is_error(env->msgs[k].content)) {
            err_cnt++;
        }
        if (loop_tool_result_is_env_blocker(env->msgs[k].content)) {
            saw_env_blocker = true;
        }
    }
    for (size_t ci = 0; ci < n_calls; ci++) {
        const char* cname = env->msgs[asst_idx].tool_calls[ci].name;
        const char* ctid = env->msgs[asst_idx].tool_calls[ci].id;
        if (loop_tool_is_progress_action(cname)) {
            saw_progress = true;
        }
        if (cname && strcmp(cname, "apply_patch") == 0) {
            saw_patch = true;
            bool patch_err = (err_cnt > 0);
            if (ctid && ctid[0]) {
                for (size_t k = mc_before; k < env->mc; k++) {
                    if (env->msgs[k].tool_call_id &&
                        strcmp(env->msgs[k].tool_call_id, ctid) == 0) {
                        patch_err = loop_tool_result_is_error(env->msgs[k].content);
                        break;
                    }
                }
            }
            if (!patch_err) {
                saw_patch_ok = true;
            }
        }
    }
    if (saw_patch_ok) {
        seg->env_blocker_hits = 0;
        seg->consecutive_patch_fails = 0;
    } else {
        if (saw_env_blocker) {
            seg->env_blocker_hits++;
        }
        if (saw_patch) {
            seg->consecutive_patch_fails++;
        }
    }
    if (saw_progress) {
        seg->consecutive_readonly_turns = 0;
    } else {
        seg->consecutive_readonly_turns++;
    }
    if (seg->consecutive_patch_fails >= 2 && seg->patch_fail_nudges < 2) {
        seg->patch_fail_nudges++;
        seg->consecutive_patch_fails = 0;
        (void)loop_append_user_notice(
            &env->msgs,
            &env->mc,
            "[Runtime notice] Repeated apply_patch failures. Re-read the exact target line "
            "range first, then retry with a smaller unique match.");
    }
    if (ctx->enable_coding_tools && !ctx->plan_mode &&
        ctx->sandbox_mode != AI_SANDBOX_READ_ONLY &&
        seg->consecutive_readonly_turns >= 8 && seg->explore_nudges < 2) {
        seg->explore_nudges++;
        seg->consecutive_readonly_turns = 0;
        (void)loop_append_user_notice(
            &env->msgs,
            &env->mc,
            "[Runtime notice] 8 consecutive read-only turns without editing or running checks. "
            "Consolidate what you found and apply the minimal fix (with verify) or report any "
            "blocker concisely.");
    }
    if (seg->env_blocker_hits >= 3 && seg->env_nudges < 2) {
        seg->env_nudges++;
        seg->env_blocker_hits = 0;
        (void)loop_append_user_notice(
            &env->msgs,
            &env->mc,
            "[Runtime notice] Offline/read-only sandbox blocked repeated commands. "
            "Skip installs and network calls; use minimal edits and local checks.");
    }
    if (err_cnt == appended) {
        seg->consecutive_all_err_turns++;
        uint64_t sig = loop_turn_calls_signature(env->msgs[asst_idx].tool_calls, n_calls);
        if (sig == seg->last_err_sig) {
            seg->consecutive_same_err++;
        } else {
            seg->last_err_sig = sig;
            seg->consecutive_same_err = 1;
        }
    } else {
        seg->consecutive_all_err_turns = 0;
        seg->consecutive_same_err = 0;
        seg->last_err_sig = 0;
    }
    if ((seg->consecutive_same_err >= 3 || seg->consecutive_all_err_turns >= 5) && seg->doom_nudges < 2) {
        seg->doom_nudges++;
        seg->consecutive_same_err = 0;
        seg->consecutive_all_err_turns = 0;
        seg->seen_count = 0;
        (void)loop_append_user_notice(
            &env->msgs,
            &env->mc,
            "[Runtime notice] Consecutive tool calls failed. Stop retrying the same call; "
            "check the error, change approach, or report the blocker concisely.");
    }
}
