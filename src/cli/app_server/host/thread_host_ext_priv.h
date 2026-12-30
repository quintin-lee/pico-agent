#pragma once

#include "cli/app_server/host/thread_host_repo_priv.h"

#include <stdbool.h>
#include <stddef.h>

/* thread_host_ext.c */
bool th_resolve_optional_ws(thread_host_t*      h,
                            const csilk_json_t* params,
                            th_repo_target_t*   out,
                            bool*               out_has_project,
                            char*               err_buf,
                            size_t              err_cap);
bool th_dispatch_ext_request(thread_host_t*      h,
                             const csilk_json_t* id_node,
                             const char*         method,
                             const csilk_json_t* params);

/* thread_host_skills.c */
bool th_is_safe_skill_name(const char* name);
int  th_ensure_dir_0700(const char* path, char* err_buf, size_t err_cap);
int  th_write_file_atomic_0600(const char* path, const char* content, size_t len, char* err_buf, size_t err_cap);
int  th_skill_write_atomic(const char* skills_root,
                           const char* skill_name,
                           const char* skill_md,
                           const char* openai_yaml,
                           char*       err_buf,
                           size_t      err_cap);
int  th_skill_remove_safe(const char* skills_root, const char* skill_name, char* err_buf, size_t err_cap);
void th_handle_skills_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_skills_read(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_skills_save(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_skills_delete(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);

/* thread_host_plugins.c */
void th_handle_plugins_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_plugins_install(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_plugins_toggle(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_plugins_uninstall(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_plugins_trust(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);

/* thread_host_config.c */
void th_handle_config_read(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_config_update(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_config_trust(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_features_update(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_hooks_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_models_list(thread_host_t* h, const csilk_json_t* id_node);
void th_handle_doctor_run(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
