#include "cli/tui/coding_tui_priv.h"
#include "cli/config/coding_config.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void
tui_wake(tui_app_t* app)
{
    if (app->wake_pipe[1] >= 0) {
        char    b = 'u';
        ssize_t r = write(app->wake_pipe[1], &b, 1);
        (void)r;
    }
}

size_t
tui_add_entry_locked(tui_app_t* app, entry_kind_t kind, const char* title, const char* text)
{
    if (app->entry_count >= TUI_MAX_ENTRIES) {
        sb_free(&app->entries[0].text);
        sb_free(&app->entries[0].output);
        memmove(&app->entries[0],
                &app->entries[1],
                (app->entry_count - 1) * sizeof(tui_entry_t));
        app->entry_count--;
        if (app->has_active_asst && app->active_asst_idx > 0) {
            app->active_asst_idx--;
        } else {
            app->has_active_asst = false;
        }
        if (app->has_active_think && app->active_think_idx > 0) {
            app->active_think_idx--;
        } else {
            app->has_active_think = false;
        }
        if (app->active_shell_entry_idx > 0) {
            app->active_shell_entry_idx--;
        }
        if (app->active_web_entry_idx > 0) {
            app->active_web_entry_idx--;
        }
    }
    if (app->entry_count >= app->entry_cap) {
        size_t       ncap = (app->entry_cap == 0) ? 32 : app->entry_cap * 2;
        tui_entry_t* ne = (tui_entry_t*)realloc(app->entries, ncap * sizeof(tui_entry_t));
        if (!ne) {
            return app->entry_count > 0 ? app->entry_count - 1 : 0;
        }
        app->entries = ne;
        app->entry_cap = ncap;
    }
    size_t idx = app->entry_count++;
    memset(&app->entries[idx], 0, sizeof(tui_entry_t));
    app->entries[idx].kind = kind;
    if (title && title[0]) {
        snprintf(app->entries[idx].title, sizeof(app->entries[idx].title), "%s", title);
    }
    if (text && text[0]) {
        sb_append(&app->entries[idx].text, text);
    }
    app->dirty = true;
    return idx;
}

void
tui_add_system_msg(tui_app_t* app, const char* text)
{
    pthread_mutex_lock(&app->state_lock);
    tui_add_entry_locked(app, ENTRY_SYSTEM, "", text);
    app->scroll_offset = 0;
    pthread_mutex_unlock(&app->state_lock);
}

void
tui_add_error_msg(tui_app_t* app, const char* text)
{
    pthread_mutex_lock(&app->state_lock);
    tui_add_entry_locked(app, ENTRY_ERROR, "Error", text);
    app->scroll_offset = 0;
    pthread_mutex_unlock(&app->state_lock);
}

void
tui_refresh_git_summary(tui_app_t* app)
{
    char branch[128] = {0};
    int  dirty = 0;
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);

    pico_cli_git_summary(ws_copy, branch, sizeof(branch), &dirty);

    pthread_mutex_lock(&app->state_lock);
    snprintf(app->git_branch, sizeof(app->git_branch), "%s", branch);
    app->git_dirty_count = dirty;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
}

void
tui_save_session_locked(tui_app_t* app)
{
    if (app->ephemeral || !app->history || csilk_json_array_size(app->history) == 0) {
        return;
    }
    pico_cli_session_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    snprintf(meta.id, sizeof(meta.id), "%s", app->session_id);
    if (app->session_title[0]) {
        snprintf(meta.title, sizeof(meta.title), "%s", app->session_title);
    }
    snprintf(meta.workspace_root, sizeof(meta.workspace_root), "%s", app->workspace_root);
    snprintf(meta.provider, sizeof(meta.provider), "%s", app->provider);
    snprintf(meta.model, sizeof(meta.model), "%s", app->model);
    snprintf(meta.reasoning_effort, sizeof(meta.reasoning_effort), "%s", app->reasoning_effort);
    meta.sandbox = app->sandbox;
    meta.approval = app->approval;
    meta.updated_at = (int64_t)time(NULL);
    meta.total_tokens = app->session_total_tokens;
    meta.prompt_tokens = app->session_prompt_tokens;
    meta.completion_tokens = app->session_completion_tokens;
    meta.cached_tokens = app->session_cached_tokens;
    meta.reasoning_tokens = app->session_reasoning_tokens;
    meta.compact_count = app->compact_count;
    meta.last_prompt_tokens = app->last_prompt_tokens;
    meta.total_cost = app->session_cost;
    if (app->is_worktree) {
        snprintf(meta.worktree_base_repo, sizeof(meta.worktree_base_repo), "%s", app->worktree_base_repo);
        snprintf(meta.worktree_name, sizeof(meta.worktree_name), "%s", app->worktree_name);
    }
    pico_cli_session_save(&meta, app->history);
}

void
tui_add_compact_entry_locked(tui_app_t*  app,
                             const char* trigger,
                             const char* strategy,
                             size_t      msgs_compacted,
                             size_t      tok_before,
                             size_t      tok_after,
                             const char* summary)
{
    char   title[128];
    size_t saved_pct = (tok_before > tok_after && tok_before > 0)
                           ? (((tok_before - tok_after) * 100) / tok_before)
                           : 0;
    if (saved_pct > 100) {
        saved_pct = 100;
    }
    if (strategy && strcmp(strategy, "micro") == 0) {
        snprintf(title,
                 sizeof(title),
                 "Context micro-compacted (%.16s · %zu tool outputs · ~%zu -> ~%zu tok)",
                 (trigger && trigger[0]) ? trigger : "mid_turn",
                 msgs_compacted,
                 tok_before,
                 tok_after);
    } else {
        snprintf(title,
                 sizeof(title),
                 "Context compacted (%.16s · %.16s · %zu msgs · ~%zu -> ~%zu tok)",
                 (trigger && trigger[0]) ? trigger : "manual",
                 (strategy && strategy[0]) ? strategy : "heuristic",
                 msgs_compacted,
                 tok_before,
                 tok_after);
    }
    if (saved_pct > 0) {
        size_t tlen = strlen(title);
        if (tlen > 0 && title[tlen - 1] == ')' && tlen + 12 < sizeof(title)) {
            snprintf(title + tlen - 1, sizeof(title) - (tlen - 1), ", -%u%%)", (unsigned)saved_pct);
        }
    }
    tui_add_entry_locked(app, ENTRY_COMPACT, title, summary ? summary : "");
}

void
tui_rebuild_transcript_from_history_locked(tui_app_t* app)
{
    for (size_t i = 0; i < app->entry_count; i++) {
        sb_free(&app->entries[i].text);
        sb_free(&app->entries[i].output);
    }
    app->entry_count = 0;
    app->has_active_asst = false;
    app->has_active_think = false;
    app->scroll_offset = 0;

    if (!app->history || !csilk_json_is_array(app->history)) {
        return;
    }
    size_t n = csilk_json_array_size(app->history);
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* m = csilk_json_array_get(app->history, i);
        const char*   role = m ? csilk_json_get_string(m, "role") : NULL;
        const char*   content = m ? csilk_json_get_string(m, "content") : NULL;
        if (!role || !content) {
            continue;
        }
        csilk_json_t* cmeta = csilk_json_get_object(m, "pico_compact");
        if (cmeta) {
            const char* trig = csilk_json_get_string(cmeta, "trigger");
            const char* strat = csilk_json_get_string(cmeta, "strategy");
            csilk_json_t* mc_v = csilk_json_get(cmeta, "compacted_messages");
            csilk_json_t* tb_v = csilk_json_get(cmeta, "tokens_before");
            csilk_json_t* ta_v = csilk_json_get(cmeta, "tokens_after");
            size_t mc = (mc_v && csilk_json_is_number(mc_v)) ? (size_t)csilk_json_number_value(mc_v) : 0;
            size_t tb = (tb_v && csilk_json_is_number(tb_v)) ? (size_t)csilk_json_number_value(tb_v) : 0;
            size_t ta = (ta_v && csilk_json_is_number(ta_v)) ? (size_t)csilk_json_number_value(ta_v) : 0;
            tui_add_compact_entry_locked(app, trig, strat, mc, tb, ta, content);
        } else if (strcmp(role, "user") == 0) {
            tui_add_entry_locked(app, ENTRY_USER, "You", content);
        } else if (strcmp(role, "assistant") == 0) {
            tui_add_entry_locked(app, ENTRY_ASSISTANT, "Agent", content);
        } else {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", content);
        }
    }
}

void
tui_clear_at_cache(tui_app_t* app)
{
    for (int i = 0; i < app->at_cache_count; i++) {
        free(app->at_cache_items[i]);
        app->at_cache_items[i] = NULL;
    }
    app->at_cache_count = 0;
    app->at_cache_valid = false;
    app->at_cache_query[0] = '\0';
}

bool
tui_detect_at_token(const tui_app_t* app, size_t* out_start, size_t* out_end, char* out_query, size_t qcap)
{
    if (!app->input.data || app->cursor == 0) {
        return false;
    }
    const char* s = app->input.data;
    size_t      cur = app->cursor <= app->input.len ? app->cursor : app->input.len;
    size_t      p = cur;
    while (p > 0) {
        unsigned char ch = (unsigned char)s[p - 1];
        if (isspace(ch) || ch == '"' || ch == '\'' || ch == '<' || ch == '>') {
            break;
        }
        if (ch == '@') {
            bool boundary = (p == 1 || isspace((unsigned char)s[p - 2]) ||
                             s[p - 2] == '(' || s[p - 2] == '[' || s[p - 2] == ',');
            if (!boundary) {
                return false;
            }
            size_t qlen = cur - p;
            if (qlen >= qcap) {
                return false;
            }
            if (out_start) {
                *out_start = p - 1;
            }
            if (out_end) {
                *out_end = cur;
            }
            if (out_query) {
                memcpy(out_query, s + p, qlen);
                out_query[qlen] = '\0';
            }
            return true;
        }
        p--;
    }
    return false;
}

bool
tui_detect_dollar_token(const tui_app_t* app, size_t* out_start, size_t* out_end, char* out_query, size_t qcap)
{
    if (!app->input.data || app->cursor == 0) {
        return false;
    }
    const char* s = app->input.data;
    size_t      cur = app->cursor <= app->input.len ? app->cursor : app->input.len;
    size_t      p = cur;
    while (p > 0) {
        unsigned char ch = (unsigned char)s[p - 1];
        if (isspace(ch) || ch == '"' || ch == '\'' || ch == '<' || ch == '>') {
            break;
        }
        if (ch == '$') {
            bool boundary = (p == 1 || isspace((unsigned char)s[p - 2]) ||
                             s[p - 2] == '(' || s[p - 2] == '[' || s[p - 2] == ',');
            if (!boundary) {
                return false;
            }
            size_t qlen = cur - p;
            if (qlen >= qcap) {
                return false;
            }
            if (out_start) {
                *out_start = p - 1;
            }
            if (out_end) {
                *out_end = cur;
            }
            if (out_query) {
                memcpy(out_query, s + p, qlen);
                out_query[qlen] = '\0';
            }
            return true;
        }
        p--;
    }
    return false;
}

popup_kind_t
tui_update_popup(tui_app_t* app, int* out_indices, int* out_count)
{
    if (out_count) {
        *out_count = 0;
    }
    if (app->approval_pending || app->user_input_pending || app->popup_dismissed) {
        return POPUP_NONE;
    }
    const char* inp = app->input.data ? app->input.data : "";
    if (inp[0] == '/' && strchr(inp, ' ') == NULL && strchr(inp, '\n') == NULL) {
        int cnt = 0;
        for (size_t i = 0; i < k_slash_cmd_count && cnt < TUI_MAX_POPUP_ITEMS; i++) {
            if (strncmp(k_slash_cmds[i].cmd, inp, strlen(inp)) == 0) {
                if (out_indices) {
                    out_indices[cnt] = (int)i;
                }
                cnt++;
            }
        }
        if (cnt > 0) {
            if (app->popup_sel >= cnt) {
                app->popup_sel = 0;
            }
            if (out_count) {
                *out_count = cnt;
            }
            return POPUP_SLASH;
        }
    }
    char query[256] = {0};
    if (tui_detect_at_token(app, NULL, NULL, query, sizeof(query))) {
        if (!app->at_cache_valid || strcmp(app->at_cache_query, query) != 0 ||
            strcmp(app->at_cache_ws, app->workspace_root) != 0) {
            tui_clear_at_cache(app);
            snprintf(app->at_cache_query, sizeof(app->at_cache_query), "%s", query);
            snprintf(app->at_cache_ws, sizeof(app->at_cache_ws), "%s", app->workspace_root);
            app->at_cache_count = (int)pico_cli_find_workspace_files(
                app->workspace_root, query, app->at_cache_items, TUI_MAX_POPUP_ITEMS);
            app->at_cache_valid = true;
            app->popup_sel = 0;
        }
        if (app->at_cache_count > 0) {
            if (app->popup_sel >= app->at_cache_count) {
                app->popup_sel = 0;
            }
            if (out_count) {
                *out_count = app->at_cache_count;
            }
            return POPUP_AT_FILE;
        }
    }
    if (app->input.data && strncmp(app->input.data, "/prompts:", 9) == 0 &&
        strchr(app->input.data + 9, ' ') == NULL) {
        const char* pq = app->input.data + 9;
        coding_prompt_meta_t pmetas[64];
        size_t               pn = coding_prompts_discover(app->workspace_root, pmetas, 64);
        int                  pcnt = 0;
        for (size_t i = 0; i < pn && pcnt < TUI_MAX_POPUP_ITEMS; i++) {
            if (!pq[0] || strcasestr(pmetas[i].name, pq) != NULL) {
                snprintf(app->skill_cache_names[pcnt], 128, "%.127s", pmetas[i].name);
                snprintf(app->skill_cache_descs[pcnt], 160, "%.159s", pmetas[i].description);
                pcnt++;
            }
        }
        app->skill_cache_count = pcnt;
        if (pcnt > 0) {
            if (app->popup_sel >= pcnt) {
                app->popup_sel = 0;
            }
            if (out_count) {
                *out_count = pcnt;
            }
            return POPUP_PROMPT;
        }
    }
    char sk_query[128] = {0};
    if (tui_detect_dollar_token(app, NULL, NULL, sk_query, sizeof(sk_query))) {
        coding_skill_meta_t skills[64];
        size_t              sn = coding_skills_discover(app->workspace_root, skills, 64);
        int                 scnt = 0;
        for (size_t i = 0; i < sn && scnt < TUI_MAX_POPUP_ITEMS; i++) {
            if (!sk_query[0] || strcasestr(skills[i].name, sk_query) != NULL) {
                snprintf(app->skill_cache_names[scnt], 128, "%.127s", skills[i].name);
                snprintf(app->skill_cache_descs[scnt], 160, "%.159s", skills[i].description);
                scnt++;
            }
        }
        app->skill_cache_count = scnt;
        if (scnt > 0) {
            if (app->popup_sel >= scnt) {
                app->popup_sel = 0;
            }
            if (out_count) {
                *out_count = scnt;
            }
            return POPUP_SKILL;
        }
    }
    return POPUP_NONE;
}

void
tui_cycle_mode(tui_app_t* app)
{
    pico_config_requirements_t* reqs =
        (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
    bool has_reqs = (reqs && pico_coding_requirements_load(reqs, false, NULL, 0) == 0 && reqs->loaded);

    pthread_mutex_lock(&app->state_lock);
    int cur = (app->sandbox == AI_SANDBOX_READ_ONLY)
                  ? 2
                  : (app->approval == AI_APPROVAL_NEVER ? 1 : 0);
    /* Order: 0=EDIT (workspace-write+on-request), 1=AUTO (workspace-write+never), 2=PLAN (read-only+on-request) */
    const ai_sandbox_mode_t    m_sb[3] = {AI_SANDBOX_WORKSPACE_WRITE, AI_SANDBOX_WORKSPACE_WRITE, AI_SANDBOX_READ_ONLY};
    const ai_approval_policy_t m_ap[3] = {AI_APPROVAL_ON_REQUEST, AI_APPROVAL_NEVER, AI_APPROVAL_ON_REQUEST};
    const bool                 m_pl[3] = {false, false, true};
    const char*                m_lbl[3] = {
        "Mode switched to EDIT (workspace-write + on-request)",
        "Mode switched to AUTO (workspace-write + never)",
        "Mode switched to PLAN (read-only + on-request)"};

    int next = -1;
    for (int step = 1; step <= 3; step++) {
        int cand = (cur + step) % 3;
        if (!has_reqs ||
            (pico_coding_requirements_allows_sandbox(reqs, m_sb[cand]) &&
             pico_coding_requirements_allows_approval(reqs, m_ap[cand]))) {
            next = cand;
            break;
        }
    }
    if (next < 0) {
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", "No alternate mode permitted by administrator requirements.");
    } else {
        app->sandbox = m_sb[next];
        app->approval = m_ap[next];
        app->plan_mode = m_pl[next];
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", m_lbl[next]);
    }
    app->scroll_offset = 0;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    free(reqs);
}

void
tui_pop_trailing_user_locked(tui_app_t* app)
{
    if (!app->history || !csilk_json_is_array(app->history)) {
        return;
    }
    size_t n = csilk_json_array_size(app->history);
    if (n == 0) {
        return;
    }
    csilk_json_t* last = csilk_json_array_get(app->history, n - 1);
    const char*   role = last ? csilk_json_get_string(last, "role") : NULL;
    if (role && strcmp(role, "user") == 0) {
        csilk_json_t* next = csilk_json_array();
        for (size_t i = 0; i + 1 < n; i++) {
            csilk_json_t* item = csilk_json_array_get(app->history, i);
            if (item) {
                csilk_json_array_append(next, csilk_json_copy(item));
            }
        }
        csilk_json_free(app->history);
        app->history = next;
    }
}

void
tui_clear_pasted_chunks(tui_app_t* app)
{
    if (!app) {
        return;
    }
    for (size_t i = 0; i < app->pasted_count && i < 8; i++) {
        free(app->pasted_chunks[i]);
        app->pasted_chunks[i] = NULL;
    }
    app->pasted_count = 0;
}

char*
tui_expand_paste_pills(tui_app_t* app, const char* raw)
{
    if (!raw) {
        return NULL;
    }
    if (!app || app->pasted_count == 0 || strstr(raw, "[Pasted #") == NULL) {
        return strdup(raw);
    }
    sbuf_t out = {0};
    const char* p = raw;
    while (*p) {
        if (strncmp(p, "[Pasted #", 9) == 0) {
            char* end = NULL;
            long  idx = strtol(p + 9, &end, 10);
            if (end && end != p + 9 && *end == ':' && idx >= 1 && (size_t)idx <= app->pasted_count) {
                const char* close_b = strchr(end, ']');
                if (close_b && app->pasted_chunks[idx - 1]) {
                    sb_append(&out, app->pasted_chunks[idx - 1]);
                    p = close_b + 1;
                    continue;
                }
            }
        }
        sb_append_n(&out, p, 1);
        p++;
    }
    return out.data ? out.data : strdup("");
}

bool
tui_is_exploration_tool_entry(const tui_entry_t* e)
{
    if (!e || e->kind != ENTRY_TOOL || !e->done || e->is_err) {
        return false;
    }
    return (strcmp(e->title, "read_file") == 0 ||
            strcmp(e->title, "list_dir") == 0 ||
            strcmp(e->title, "search_files") == 0 ||
            strcmp(e->title, "find_files") == 0 ||
            strcmp(e->title, "file_outline") == 0 ||
            strcmp(e->title, "lsp_query") == 0);
}

int64_t
tui_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

const char*
tui_sandbox_backend_label(const tui_app_t* app)
{
    if (!app) {
        return "direct";
    }
    if (app->sandbox == AI_SANDBOX_DANGER_FULL_ACCESS) {
        return "danger-full-access";
    }
    if (app->bwrap_ok) {
        return "bwrap";
    }
    if (app->landlock_ok) {
        return "landlock";
    }
    return "direct";
}

void
tui_push_history(tui_app_t* app, const char* line)
{
    if (!line || !line[0]) {
        return;
    }
    if (app->hist_count > 0 && strcmp(app->input_hist[app->hist_count - 1], line) == 0) {
        return;
    }
    if (app->hist_count >= TUI_MAX_INPUT_HIST) {
        free(app->input_hist[0]);
        memmove(&app->input_hist[0],
                &app->input_hist[1],
                (size_t)(TUI_MAX_INPUT_HIST - 1) * sizeof(char*));
        app->hist_count--;
    }
    app->input_hist[app->hist_count++] = strdup(line);
    if (!app->history_disabled) {
        (void)pico_cli_history_append(line);
    }
}

bool
tui_is_running(tui_app_t* app)
{
    pthread_mutex_lock(&app->state_lock);
    bool r = app->turn_running;
    pthread_mutex_unlock(&app->state_lock);
    return r;
}

bool
tui_shell_escape_single_quoted(const char* src, char* out, size_t cap)
{
    if (!src || !out || cap < 3) {
        return false;
    }
    size_t pos = 0;
    out[pos++] = '\'';
    for (const char* p = src; *p; p++) {
        if (*p == '\'') {
            if (pos + 4 >= cap) {
                return false;
            }
            memcpy(out + pos, "'\\''", 4);
            pos += 4;
        } else {
            if (pos + 1 >= cap) {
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
