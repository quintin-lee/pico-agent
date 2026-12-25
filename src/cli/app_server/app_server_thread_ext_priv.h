#pragma once

#include "cli/app_server/app_server_priv.h"

#include <stdbool.h>
#include <stddef.h>

bool          app_server_thread_ext_priv_sessions_dir_path(char* out, size_t cap);
bool          app_server_thread_ext_priv_ext_path(const char* thread_id, char* out, size_t cap);
bool          app_server_thread_ext_priv_sections_path(char* out, size_t cap);
int           app_server_thread_ext_priv_lock(const char* path, bool exclusive);
void          app_server_thread_ext_priv_unlock(int fd);
csilk_json_t* app_server_thread_ext_priv_read_json_or_empty(const char* path);
int           app_server_thread_ext_priv_write_json_atomic(const char* path, const csilk_json_t* doc);
void          app_server_thread_ext_priv_gen_id(const char* pfx, char* out, size_t cap);
