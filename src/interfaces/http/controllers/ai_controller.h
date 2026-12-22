#pragma once

#include "csilk/csilk.h"
#include <stdbool.h>
#include <stdint.h>

void api_ai_models_handler(csilk_ctx_t* c);
void api_ai_chat_handler(csilk_ctx_t* c);
void api_ai_sessions_list_handler(csilk_ctx_t* c);
void api_ai_sessions_sync_handler(csilk_ctx_t* c);
void api_ai_sessions_create_handler(csilk_ctx_t* c);
void api_ai_sessions_get_handler(csilk_ctx_t* c);
void api_ai_sessions_update_handler(csilk_ctx_t* c);
void api_ai_sessions_delete_handler(csilk_ctx_t* c);
void api_ai_messages_list_handler(csilk_ctx_t* c);
void api_ai_messages_sync_handler(csilk_ctx_t* c);
void api_ai_settings_get_handler(csilk_ctx_t* c);
void api_ai_settings_update_handler(csilk_ctx_t* c);
void api_ai_test_connection_handler(csilk_ctx_t* c);
void api_ai_fetch_models_handler(csilk_ctx_t* c);
void api_ai_action_confirm_handler(csilk_ctx_t* c);
bool
ai_confirm_has_explicit_ledger(const char* lid_header, const char* lid_query, int64_t body_lid);
void api_ai_action_confirm_batch_handler(csilk_ctx_t* c);
void
ai_message_mark_action_executed(csilk_db_pool_t* pool, int64_t user_id, const char* draft_token);
void api_ai_workflows_list_handler(csilk_ctx_t* c);
void api_ai_workflows_run_handler(csilk_ctx_t* c);

void register_ai_routes(csilk_app_t* app);
