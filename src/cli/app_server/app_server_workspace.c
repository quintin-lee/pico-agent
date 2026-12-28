#include "cli/app_server/app_server_priv.h"
#include "cli/app_server/app_server_fs_priv.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"

#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

bool
app_srv_validate_add_dirs(app_server_t*       srv,
                          const csilk_json_t* add_dirs,
                          char                out_dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX],
                          size_t*             out_count,
                          char*               err_buf,
                          size_t              err_cap)
{
    if (!add_dirs || !csilk_json_is_array(add_dirs)) {
        return true;
    }
    if (srv->sandbox == AI_SANDBOX_READ_ONLY) {
        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "add_dirs cannot be modified in read-only sandbox");
        }
        return false;
    }
    size_t count = 0;
    size_t adn = csilk_json_array_size(add_dirs);
    for (size_t i = 0; i < adn && count < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        const char* ds = csilk_json_string_value(csilk_json_array_get(add_dirs, i));
        if (!ds || !ds[0]) {
            continue;
        }
        char        real[PATH_MAX];
        struct stat st;
        if (!realpath(ds, real) || stat(real, &st) != 0 || !S_ISDIR(st.st_mode)) {
            if (err_buf && err_cap) {
                snprintf(err_buf, err_cap, "add_dirs entry is not an existing directory");
            }
            return false;
        }
        if (strcmp(real, "/") == 0 || app_server_fs_priv_is_protected(real)) {
            if (err_buf && err_cap) {
                snprintf(err_buf, err_cap, "add_dirs entry is restricted");
            }
            return false;
        }
        snprintf(out_dirs[count++], PATH_MAX, "%s", real);
    }
    if (out_count) {
        *out_count = count;
    }
    return true;
}

void
app_srv_handle_workspace_set(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* path = params ? csilk_json_get_string(params, "path") : NULL;
    const char* sandbox_s = params ? csilk_json_get_string(params, "sandbox_mode") : NULL;
    const char* approval_s = params ? csilk_json_get_string(params, "approval_policy") : NULL;
    bool        reset_session = params ? (csilk_json_get_bool(params, "reset_session") != 0) : false;

    char next_real[PATH_MAX] = {0};
    if (path && path[0]) {
        if (!realpath(path, next_real)) {
            app_srv_send_error_with_id(srv, id_node, -32602, "workspace path does not exist");
            return;
        }
        struct stat st;
        if (stat(next_real, &st) != 0 || !S_ISDIR(st.st_mode)) {
            app_srv_send_error_with_id(srv, id_node, -32602, "workspace path must be a directory");
            return;
        }
    }

    if ((sandbox_s && sandbox_s[0]) || (approval_s && approval_s[0])) {
        pico_config_requirements_t* reqs = (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
        char                        rerr[256] = {0};
        if (reqs && pico_coding_requirements_load(reqs, srv->strict_config, rerr, sizeof(rerr)) != 0) {
            free(reqs);
            app_srv_send_error_with_id(srv, id_node, -32003, rerr[0] ? rerr : "requirements error");
            return;
        }
        if (reqs && reqs->loaded) {
            if (sandbox_s && sandbox_s[0] &&
                !pico_coding_requirements_allows_sandbox(reqs, ai_sandbox_mode_from_string(sandbox_s))) {
                free(reqs);
                app_srv_send_error_with_id(srv, id_node, -32003, "sandbox_mode disallowed by requirements");
                return;
            }
            if (approval_s && approval_s[0] &&
                !pico_coding_requirements_allows_approval(reqs, ai_approval_policy_from_string(approval_s))) {
                free(reqs);
                app_srv_send_error_with_id(srv, id_node, -32003, "approval_policy disallowed by requirements");
                return;
            }
        }
        free(reqs);
    }

    const csilk_json_t* add_dirs = params ? csilk_json_get_array(params, "add_dirs") : NULL;
    char                valid_dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t              valid_dir_count = 0;
    char                dir_err[128] = {0};
    if (add_dirs && csilk_json_is_array(add_dirs)) {
        if (!app_srv_validate_add_dirs(srv, add_dirs, valid_dirs, &valid_dir_count, dir_err, sizeof(dir_err))) {
            app_srv_send_error_with_id(srv, id_node, -32003, dir_err[0] ? dir_err : "invalid add_dirs");
            return;
        }
    }

    pthread_mutex_lock(&srv->state_lock);
    if ((reset_session || next_real[0]) && srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        app_srv_send_error_with_id(srv, id_node, -32001, "cannot change workspace or reset session while a turn is running");
        return;
    }
    bool ws_changed = false;
    if (next_real[0]) {
        snprintf(srv->workspace_root, sizeof(srv->workspace_root), "%s", next_real);
        ws_changed = true;
    }
    if (sandbox_s && sandbox_s[0]) {
        srv->sandbox = ai_sandbox_mode_from_string(sandbox_s);
    }
    if (approval_s && approval_s[0]) {
        srv->approval = ai_approval_policy_from_string(approval_s);
    }
    if (add_dirs && csilk_json_is_array(add_dirs)) {
        srv->extra_writable_dir_count = valid_dir_count;
        for (size_t i = 0; i < valid_dir_count; i++) {
            memcpy(srv->extra_writable_dirs[i], valid_dirs[i], PATH_MAX);
            srv->extra_writable_dirs[i][PATH_MAX - 1] = '\0';
        }
    }
    char old_sid_copy[64] = {0};
    if (reset_session) {
        snprintf(old_sid_copy, sizeof(old_sid_copy), "%s", srv->session_id);
        csilk_json_free(srv->history);
        srv->history = csilk_json_array();
        pico_cli_session_generate_id(srv->session_id, sizeof(srv->session_id));
        srv->session_gen++;
        srv->session_title[0] = '\0';
        ai_approval_session_cache_clear(&srv->approval_cache);
    }
    char ws_copy[PATH_MAX];
    char sid_copy[64];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    snprintf(sid_copy, sizeof(sid_copy), "%s", srv->session_id);
    ai_sandbox_mode_t    sb = srv->sandbox;
    ai_approval_policy_t ap = srv->approval;
    pthread_mutex_unlock(&srv->state_lock);

    if (ws_changed) {
        pico_asrv_cfg_reload_into_srv(srv);
    }
    if (reset_session && old_sid_copy[0]) {
        coding_hooks_run_session_end(ws_copy, old_sid_copy, "workspace_reset");
    }

    char* hook_ctx = NULL;
    if (next_real[0] || reset_session) {
        coding_hooks_run_session_start(ws_copy, sid_copy, reset_session ? "reset" : "workspace_set", &hook_ctx);
    }

    char* branch = NULL;
    char* status = NULL;
    coding_get_git_diff(ws_copy, &branch, &status, NULL);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "workspace_root", ws_copy);
    csilk_json_add_string(res, "sandbox_mode", ai_sandbox_mode_to_string(sb));
    csilk_json_add_string(res, "approval_policy", ai_approval_policy_to_string(ap));
    csilk_json_add_string(res, "git_branch", branch ? branch : "");
    csilk_json_add_string(res, "git_status", status ? status : "");
    if (hook_ctx && hook_ctx[0]) {
        csilk_json_add_string(res, "session_start_context", hook_ctx);
    }
    free(hook_ctx);
    free(branch);
    free(status);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_git_diff(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    char* branch = NULL;
    char* status = NULL;
    char* diff = NULL;
    coding_get_git_diff(ws_copy, &branch, &status, &diff);

    bool diff_truncated = false;
    if (diff) {
        size_t dlen = strlen(diff);
        const size_t max_diff_bytes = 24576;
        if (dlen > max_diff_bytes) {
            size_t cut = max_diff_bytes;
            while (cut > 0 && ((unsigned char)diff[cut] & 0xC0) == 0x80) {
                cut--;
            }
            const char* note = "\n... [diff truncated]\n";
            size_t nlen = strlen(note);
            char* trimmed = (char*)malloc(cut + nlen + 1);
            if (trimmed) {
                memcpy(trimmed, diff, cut);
                memcpy(trimmed + cut, note, nlen + 1);
                free(diff);
                diff = trimmed;
                diff_truncated = true;
            } else {
                diff[cut] = '\0';
                diff_truncated = true;
            }
        }
        /* Replace any invalid UTF-8 byte sequences (e.g. mid-char truncation from shell_run) so yyjson never fails */
        unsigned char* u = (unsigned char*)diff;
        size_t         ulen = strlen(diff);
        for (size_t i = 0; i < ulen; ) {
            unsigned char b0 = u[i];
            if (b0 < 0x80) {
                i++;
            } else if ((b0 & 0xE0) == 0xC0 && i + 1 < ulen && (u[i + 1] & 0xC0) == 0x80 && b0 >= 0xC2) {
                i += 2;
            } else if ((b0 & 0xF0) == 0xE0 && i + 2 < ulen && (u[i + 1] & 0xC0) == 0x80 && (u[i + 2] & 0xC0) == 0x80) {
                i += 3;
            } else if ((b0 & 0xF8) == 0xF0 && i + 3 < ulen && (u[i + 1] & 0xC0) == 0x80 && (u[i + 2] & 0xC0) == 0x80 && (u[i + 3] & 0xC0) == 0x80 && b0 <= 0xF4) {
                i += 4;
            } else {
                u[i++] = '?';
            }
        }
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "branch", branch ? branch : "");
    csilk_json_add_string(res, "status", status ? status : "");
    csilk_json_add_string(res, "diff", diff ? diff : "");
    csilk_json_add_bool(res, "truncated", diff_truncated);
    free(branch);
    free(status);
    free(diff);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_skills_list(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    coding_skill_meta_t items[CODING_SKILL_DISCOVER_MAX];
    size_t              cnt = coding_skills_discover(ws_copy, items, CODING_SKILL_DISCOVER_MAX);
    csilk_json_t*       arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", items[i].name);
        csilk_json_add_string(o, "description", items[i].description);
        csilk_json_add_string(o, "display_name", items[i].display_name);
        csilk_json_add_string(o, "short_description", items[i].short_description);
        csilk_json_add_string(o, "default_prompt", items[i].default_prompt);
        csilk_json_add_bool(o, "allow_implicit_invocation", items[i].allow_implicit_invocation);
        csilk_json_add_string(o, "source", items[i].source);
        csilk_json_add_string(o, "path", items[i].path);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "skills", arr);
    app_srv_send_result_with_id(srv, id_node, res);
}

static bool
app_shell_escape_sq(const char* src, char* out, size_t cap)
{
    if (!out || cap < 3) {
        return false;
    }
    size_t pos = 0;
    out[pos++] = '\'';
    for (const char* p = src ? src : ""; *p; p++) {
        if (*p == '\'') {
            if (pos + 4 >= cap) {
                return false;
            }
            memcpy(out + pos, "'\\''", 4);
            pos += 4;
        } else {
            if (pos + 2 >= cap) {
                return false;
            }
            out[pos++] = *p;
        }
    }
    if (pos + 2 > cap) {
        return false;
    }
    out[pos++] = '\'';
    out[pos] = '\0';
    return true;
}

void
app_srv_handle_prompts_list(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    coding_prompt_meta_t items[64];
    size_t               cnt = coding_prompts_discover(ws_copy, items, 64);
    csilk_json_t*        arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", items[i].name);
        csilk_json_add_string(o, "description", items[i].description);
        csilk_json_add_string(o, "argument_hint", items[i].argument_hint);
        csilk_json_add_string(o, "source", items[i].source);
        csilk_json_add_string(o, "path", items[i].path);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "prompts", arr);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_workspace_files(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* query = params ? csilk_json_get_string(params, "query") : "";
    int         limit = params ? (int)csilk_json_as_int64(csilk_json_get(params, "limit"), 30) : 30;
    if (limit <= 0) limit = 30;
    if (limit > 100) limit = 100;
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    char*  items[100] = {0};
    size_t n = pico_cli_find_workspace_files(ws_copy, query ? query : "", items, (size_t)limit);
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        if (items[i]) {
            csilk_json_array_append(arr, csilk_json_string_new(items[i]));
            free(items[i]);
        }
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "files", arr);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_review_start(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* mode = params ? csilk_json_get_string(params, "mode") : "uncommitted";
    const char* ref = params ? csilk_json_get_string(params, "ref") : NULL;
    const char* instr = params ? csilk_json_get_string(params, "instructions") : NULL;
    char        ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    char cmd[PATH_MAX * 2 + 128];
    char esc_ref[PATH_MAX];
    if (mode && strcmp(mode, "commit") == 0 && ref && ref[0]) {
        if (ref[0] == '-' || strpbrk(ref, " \t\r\n") != NULL ||
            !app_shell_escape_sq(ref, esc_ref, sizeof(esc_ref))) {
            app_srv_send_error_with_id(srv, id_node, -32602, "invalid commit ref");
            return;
        }
        snprintf(cmd, sizeof(cmd), "git show --stat --patch %s --", esc_ref);
    } else if (mode && strcmp(mode, "base") == 0 && ref && ref[0]) {
        if (ref[0] == '-' || strpbrk(ref, " \t\r\n") != NULL ||
            !app_shell_escape_sq(ref, esc_ref, sizeof(esc_ref))) {
            app_srv_send_error_with_id(srv, id_node, -32602, "invalid base ref");
            return;
        }
        snprintf(cmd, sizeof(cmd), "git diff --stat %s...HEAD -- && git diff %s...HEAD --", esc_ref, esc_ref);
    } else {
        snprintf(cmd, sizeof(cmd), "git status --short && git diff HEAD");
    }
    coding_shell_result_t sres;
    coding_shell_run(ws_copy, NULL, cmd, AI_SANDBOX_READ_ONLY, false, 8000, NULL, NULL, NULL, &sres);
    const char* diff = (sres.stdout_buf && sres.stdout_buf[0]) ? sres.stdout_buf : "(empty diff)";
    size_t      full_len = strlen(diff);
    bool        truncated = full_len > 48000;
    size_t      take_len = truncated ? 48000 : full_len;
    size_t      pcap = take_len + 1024;
    char*       rprompt = (char*)malloc(pcap);
    if (!rprompt) {
        coding_shell_result_free(&sres);
        app_srv_send_error_with_id(srv, id_node, -32000, "out of memory");
        return;
    }
    snprintf(rprompt,
             pcap,
             "Perform a read-only code review of the changes below.%s%s\n```diff\n%.*s\n```%s",
             instr ? "\nNotes: " : "",
             instr ? instr : "",
             (int)take_len,
             diff,
             truncated ? "\n[diff truncated at 48KB; use read_file / shell_exec to inspect remaining files]" : "");
    coding_shell_result_free(&sres);

    csilk_json_t* tp = csilk_json_object();
    csilk_json_add_string(tp, "prompt", rprompt);
    csilk_json_add_string(tp, "session_id", "review");
    csilk_json_add_string(tp, "sandbox_mode", "read-only");
    free(rprompt);
    app_srv_handle_turn_start(srv, id_node, tp);
    csilk_json_free(tp);
}
