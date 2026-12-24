#include "cli/tui/coding_tui_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
tui_on_approval_request(const ai_approval_request_t* req,
                        ai_approval_decision_t*      out_decision,
                        char*                        out_feedback,
                        size_t                       feedback_cap,
                        void*                        udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    if (!req || !out_decision) {
        return -1;
    }

    pthread_mutex_lock(&app->state_lock);
    app->approval_pending = true;
    app->approval_resolved = false;
    app->approval_req = *req;
    app->approval_decision = AI_APPROVAL_DENY;
    app->approval_feedback[0] = '\0';
    app->approval_btn_idx = 0;
    app->approval_feedback_mode = false;
    sb_clear(&app->feedback_input);
    bool ring_bell = app->enable_bell;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    if (ring_bell) {
        ssize_t ignored_b = write(STDOUT_FILENO, "\x07", 1);
        (void)ignored_b;
    }
    tui_wake(app);

    *out_decision = AI_APPROVAL_DENY;
    pthread_mutex_lock(&app->state_lock);
    for (;;) {
        if (app->approval_resolved) {
            *out_decision = app->approval_decision;
            if (out_feedback && feedback_cap > 0) {
                snprintf(out_feedback, feedback_cap, "%s", app->approval_feedback);
            }
            break;
        }
        if (app->turn_cancel || app->quit_requested || g_fatal_sig) {
            *out_decision = AI_APPROVAL_DENY;
            if (out_feedback && feedback_cap > 0) {
                snprintf(out_feedback, feedback_cap, "Cancelled by user");
            }
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&app->approval_cond, &app->state_lock, &ts);
    }
    app->approval_pending = false;
    app->approval_resolved = false;
    app->approval_feedback_mode = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
    return 0;
}

int
tui_on_user_input_request(const char* call_id,
                          const char* questions_json,
                          char*       out_answers_json,
                          size_t      answers_cap,
                          void*       udata)
{
    (void)call_id;
    tui_app_t* app = (tui_app_t*)udata;
    if (!app || !questions_json || !questions_json[0] || !out_answers_json || answers_cap == 0) {
        return -1;
    }
    csilk_json_t*       root = csilk_json_parse(questions_json);
    const csilk_json_t* qarr = root ? csilk_json_get_array(root, "questions") : NULL;
    if (!qarr || !csilk_json_is_array(qarr) || csilk_json_array_size(qarr) == 0) {
        csilk_json_free(root);
        return -1;
    }

    pthread_mutex_lock(&app->state_lock);
    memset(app->ui_questions, 0, sizeof(app->ui_questions));
    memset(app->ui_answers, 0, sizeof(app->ui_answers));
    size_t n = csilk_json_array_size(qarr);
    if (n > 3) {
        n = 3;
    }
    app->ui_q_count = (int)n;
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* q = csilk_json_array_get(qarr, i);
        tui_ui_question_t*  dst = &app->ui_questions[i];
        const char*         id = q ? csilk_json_get_string(q, "id") : NULL;
        const char*         hdr = q ? csilk_json_get_string(q, "header") : NULL;
        const char*         txt = q ? csilk_json_get_string(q, "question") : NULL;
        snprintf(dst->id, sizeof(dst->id), "%s", (id && id[0]) ? id : "q");
        if (!id || !id[0]) {
            snprintf(dst->id, sizeof(dst->id), "q%zu", i + 1);
        }
        snprintf(dst->header, sizeof(dst->header), "%s", (hdr && hdr[0]) ? hdr : dst->id);
        snprintf(dst->question, sizeof(dst->question), "%s", txt ? txt : "");
        const csilk_json_t* opts = q ? csilk_json_get_array(q, "options") : NULL;
        if (opts && csilk_json_is_array(opts)) {
            size_t on = csilk_json_array_size(opts);
            for (size_t oi = 0; oi < on && oi < 6; oi++) {
                const csilk_json_t* o = csilk_json_array_get(opts, oi);
                const char*         lb = o ? csilk_json_get_string(o, "label") : NULL;
                const char*         ds = o ? csilk_json_get_string(o, "description") : NULL;
                if (lb && lb[0]) {
                    snprintf(dst->opt_labels[dst->opt_count], sizeof(dst->opt_labels[0]), "%s", lb);
                    snprintf(dst->opt_descs[dst->opt_count], sizeof(dst->opt_descs[0]), "%s", ds ? ds : "");
                    dst->opt_count++;
                }
            }
        }
    }
    csilk_json_free(root);
    app->ui_q_idx = 0;
    app->ui_opt_sel = 0;
    app->ui_custom_mode = (app->ui_questions[0].opt_count == 0);
    sb_clear(&app->ui_custom_input);
    app->user_input_pending = true;
    app->user_input_resolved = false;
    app->user_input_cancelled = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);

    int rc = -1;
    pthread_mutex_lock(&app->state_lock);
    for (;;) {
        if (app->user_input_resolved) {
            if (!app->user_input_cancelled) {
                csilk_json_t* ans = csilk_json_object();
                for (int i = 0; i < app->ui_q_count; i++) {
                    csilk_json_add_string(ans, app->ui_questions[i].id, app->ui_answers[i]);
                }
                char* s = csilk_json_serialize(ans, NULL);
                csilk_json_free(ans);
                if (s) {
                    snprintf(out_answers_json, answers_cap, "%s", s);
                    free(s);
                    rc = 0;
                }
            }
            break;
        }
        if (app->turn_cancel || app->quit_requested || g_fatal_sig) {
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&app->user_input_cond, &app->state_lock, &ts);
    }
    app->user_input_pending = false;
    app->user_input_resolved = false;
    app->user_input_cancelled = false;
    app->ui_custom_mode = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
    return rc;
}

bool
tui_on_steer_poll(char* out_msg, size_t cap, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    if (!app || !out_msg || cap == 0) {
        return false;
    }
    bool got = false;
    pthread_mutex_lock(&app->state_lock);
    if (app->steer_prompt.len > 0 && app->steer_prompt.data) {
        snprintf(out_msg, cap, "%s", app->steer_prompt.data);
        sb_clear(&app->steer_prompt);
        tui_add_entry_locked(app, ENTRY_USER, "You [steer]", out_msg);
        app->scroll_offset = 0;
        app->dirty = true;
        got = true;
    }
    pthread_mutex_unlock(&app->state_lock);
    if (got) {
        tui_wake(app);
    }
    return got;
}
