#pragma once
#include "cli/app_server/host/thread_host_priv.h"

/* Helpers shared across the thread_host_automations* translation units. */

#define AUTO_PENDING_GRACE_MS 5000

int64_t       th_automation_now_ms(void);
void          th_auto_str_copy(char* dst, size_t cap, const char* src);
void          th_auto_gen_id(const char* prefix, char* dst, size_t cap);

csilk_json_t* th_auto_load_catalog_file(thread_host_t* h, const char* filename,
                                        int expected_ver, const char* label);
csilk_json_t* th_auto_automation_to_json(const th_automation_t* a);
void          th_auto_json_into_automation(const csilk_json_t* o, th_automation_t* a);
csilk_json_t* th_auto_run_to_json(const th_run_t* r);
void          th_auto_json_into_run(const csilk_json_t* o, th_run_t* r);
csilk_json_t* th_auto_review_to_json(const th_review_t* v);
void          th_auto_json_into_review(const csilk_json_t* o, th_review_t* v);
csilk_json_t* th_auto_template_to_json(const th_template_t* t);
void          th_auto_json_into_template(const csilk_json_t* o, th_template_t* t);

void          th_auto_save_automations_locked(thread_host_t* h);
void          th_auto_save_reviews_locked(thread_host_t* h);
void          th_auto_save_templates_locked(thread_host_t* h);
int           th_auto_save_runs_locked(thread_host_t* h);
void          th_auto_enqueue_review(thread_host_t* h, const th_automation_t* a,
                                     const th_run_t* r, const char* summary);
void          th_auto_run_execute(thread_host_t* h, const th_run_t* run);

typedef struct {
    const char*          project_path;
    const char*          title;
    const char*          wt_mode;
    const char*          wt_name;
    const char*          wt_fallback;
    const char*          model;
    ai_sandbox_mode_t    eff_sb;
    ai_approval_policy_t eff_ap;
} th_thread_create_req_t;

int           th_auto_create_thread(thread_host_t* h, const th_thread_create_req_t* req,
                                    char* out_thread_id, size_t id_cap,
                                    char* out_wt_name, size_t wt_cap, bool* out_used_wt,
                                    char* err, size_t err_cap);
int           th_auto_start_turn(thread_host_t* h, const char* thread_id, const char* cwd,
                                 const char* project_path, const char* prompt,
                                 char* err, size_t err_cap);
char*         th_auto_extract_last_summary(const char* session_id, size_t cap);
const th_automation_t* th_auto_find_automation_locked(const thread_host_t* h, const char* id);

/* Shared RPC helpers between the automation RPC translation units. */
bool          th_auto_is_valid_id(const char* id);
const th_automation_t* th_auto_find_locked(const thread_host_t* h, const char* id);
void          th_auto_handle_review_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_auto_handle_review_resolve(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_auto_handle_template_list(thread_host_t* h, const csilk_json_t* id_node);
void          th_auto_handle_template_save(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_auto_handle_template_fork(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);

/* thread_host_automations_rpc.c: workspace/automation definition RPCs. */
void          th_auto_handle_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_auto_handle_save(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);

/* thread_host_automation_run_rpc.c: workspace/automation run RPCs. */
void          th_auto_handle_remove(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_auto_handle_run_now(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_auto_handle_run_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
