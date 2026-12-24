#include "services/ai/policy/permission.h"
#include "common/db.h"
#include "infrastructure/repositories/auth_repo_impl.h"
#include "csilk/core/server/server.h"
#include <pthread.h>
#include <string.h>

#define MAX_ROLE_OVERRIDES 32

typedef struct {
    int64_t        user_id;
    ai_user_role_t role;
} user_role_entry_t;

static user_role_entry_t s_role_overrides[MAX_ROLE_OVERRIDES];
static size_t            s_role_count = 0;
static pthread_mutex_t   s_role_lock = PTHREAD_MUTEX_INITIALIZER;

ai_permission_level_t
ai_permission_get_level(const char* tool_name)
{
    if (!tool_name) {
        return AI_PERM_READ;
    }
    if (strcmp(tool_name, "delete_user_memory") == 0) {
        return AI_PERM_WRITE;
    }
    if (strcmp(tool_name, "read_file") == 0 || strcmp(tool_name, "list_dir") == 0 ||
        strcmp(tool_name, "search_files") == 0 || strcmp(tool_name, "find_files") == 0 ||
        strcmp(tool_name, "file_outline") == 0 ||
        strcmp(tool_name, "lsp_query") == 0 ||
        strcmp(tool_name, "view_image") == 0 || strcmp(tool_name, "update_plan") == 0 ||
        strcmp(tool_name, "request_user_input") == 0 || strcmp(tool_name, "shell_poll") == 0 ||
        strcmp(tool_name, "shell_stop") == 0 || strcmp(tool_name, "list_agents") == 0 ||
        strcmp(tool_name, "wait_agent") == 0 || strcmp(tool_name, "list_mcp_resources") == 0 ||
        strcmp(tool_name, "read_mcp_resource") == 0) {
        return AI_PERM_READ;
    }
    if (strcmp(tool_name, "apply_patch") == 0 || strcmp(tool_name, "shell_exec") == 0 ||
        strcmp(tool_name, "run_checks") == 0 ||
        strcmp(tool_name, "shell_start") == 0 || strcmp(tool_name, "delegate_task") == 0 ||
        strcmp(tool_name, "spawn_agent") == 0 || strcmp(tool_name, "send_to_agent") == 0 ||
        strcmp(tool_name, "close_agent") == 0) {
        return AI_PERM_WRITE;
    }
    if (strncmp(tool_name, "delete_", 7) == 0 ||
        strcmp(tool_name, "reset_account") == 0 ||
        strcmp(tool_name, "confirm_l3_skill") == 0) {
        return AI_PERM_SENSITIVE;
    }
    if (strncmp(tool_name, "create_", 7) == 0 || strncmp(tool_name, "update_", 7) == 0 ||
        strncmp(tool_name, "add_", 4) == 0 || strncmp(tool_name, "set_", 4) == 0 ||
        strncmp(tool_name, "save_", 5) == 0 || strncmp(tool_name, "draft_", 6) == 0 ||
        strncmp(tool_name, "propose_", 8) == 0 || strncmp(tool_name, "confirm_", 8) == 0) {
        return AI_PERM_WRITE;
    }
    return AI_PERM_READ;
}

bool
ai_permission_role_allows(ai_user_role_t user_role, ai_permission_level_t required_level)
{
    switch (user_role) {
    case AI_USER_ROLE_GUEST:
        return false;
    case AI_USER_ROLE_VIEWER:
        return required_level == AI_PERM_READ;
    case AI_USER_ROLE_STANDARD:
        return required_level == AI_PERM_READ || required_level == AI_PERM_WRITE;
    case AI_USER_ROLE_ADMIN:
        return true;
    default:
        return false;
    }
}

ai_user_role_t
ai_permission_get_user_role(int64_t user_id)
{
    if (user_id <= 0) {
        return AI_USER_ROLE_GUEST;
    }
    pthread_mutex_lock(&s_role_lock);
    for (size_t i = 0; i < s_role_count; i++) {
        if (s_role_overrides[i].user_id == user_id) {
            ai_user_role_t r = s_role_overrides[i].role;
            pthread_mutex_unlock(&s_role_lock);
            return r;
        }
    }
    pthread_mutex_unlock(&s_role_lock);
    /* Query the user's role from the DB so admin role changes take effect immediately */
    bool is_admin = (mf_auth_repo_is_instance_admin(db_get_pool(), user_id) != 0);
    if (is_admin) {
        return AI_USER_ROLE_ADMIN;
    }
    /* Regular authenticated user: STANDARD (READ+WRITE); SENSITIVE tools still require administrator */
    return AI_USER_ROLE_STANDARD;
}

void
ai_permission_set_user_role(int64_t user_id, ai_user_role_t role)
{
    pthread_mutex_lock(&s_role_lock);
    for (size_t i = 0; i < s_role_count; i++) {
        if (s_role_overrides[i].user_id == user_id) {
            s_role_overrides[i].role = role;
            pthread_mutex_unlock(&s_role_lock);
            return;
        }
    }
    if (s_role_count < MAX_ROLE_OVERRIDES) {
        s_role_overrides[s_role_count].user_id = user_id;
        s_role_overrides[s_role_count].role = role;
        s_role_count++;
    }
    pthread_mutex_unlock(&s_role_lock);
}

bool
ai_permission_check(int64_t user_id, ai_permission_level_t required_level)
{
    ai_user_role_t role = ai_permission_get_user_role(user_id);
    return ai_permission_role_allows(role, required_level);
}
