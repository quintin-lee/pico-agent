/**
 * @file test_ai_model_policy_units.c
 * @brief Direct unit tests for model name/list resolution and tool permission policy.
 */
#include "services/ai/model/model.h"
#include "services/ai/policy/permission.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
test_model_resolution_and_list(void)
{
    char* models[] = {"prov-a", "prov-b"};
    ai_provider_t prov = {0};
    prov.models = models;
    prov.model_count = 2;

    ai_config_t cfg = {0};
    strcpy(cfg.default_model, "cfg-default");

    assert(strcmp(ai_model_resolve_name(&prov, &cfg, "req-model"), "req-model") == 0);
    assert(strcmp(ai_model_resolve_name(&prov, &cfg, ""), "cfg-default") == 0);
    assert(strcmp(ai_model_resolve_name(&prov, &cfg, NULL), "cfg-default") == 0);
    assert(strcmp(ai_model_resolve_name(&prov, NULL, NULL), "prov-a") == 0);

    cfg.default_model[0] = '\0';
    assert(strcmp(ai_model_resolve_name(&prov, &cfg, NULL), "prov-a") == 0);
    assert(strcmp(ai_model_resolve_name(NULL, &cfg, NULL), "gpt-4o") == 0);
    assert(strcmp(ai_model_resolve_name(NULL, NULL, NULL), "gpt-4o") == 0);

    ai_provider_t empty = {0};
    assert(strcmp(ai_model_resolve_name(&empty, NULL, NULL), "gpt-4o") == 0);
    empty.models = models;
    empty.model_count = 0;
    assert(strcmp(ai_model_resolve_name(&empty, NULL, NULL), "gpt-4o") == 0);

    char* listed[] = {"m1", NULL, "", "m2"};
    ai_provider_t p = {0};
    p.models = listed;
    p.model_count = 4;
    csilk_json_t* out = ai_model_list_to_json(&p);
    assert(out != NULL && csilk_json_is_array(out));
    assert(csilk_json_array_size(out) == 2);
    assert(strcmp(csilk_json_string_value(csilk_json_array_get(out, 0)), "m1") == 0);
    assert(strcmp(csilk_json_string_value(csilk_json_array_get(out, 1)), "m2") == 0);
    csilk_json_free(out);

    out = ai_model_list_to_json(NULL);
    assert(out != NULL && csilk_json_is_array(out) && csilk_json_array_size(out) == 0);
    csilk_json_free(out);
    memset(&p, 0, sizeof(p));
    out = ai_model_list_to_json(&p);
    assert(out != NULL && csilk_json_array_size(out) == 0);
    csilk_json_free(out);
    printf("[PASS] model name precedence/fallback and supported model list serialization\n");
}

static void
test_permission_levels(void)
{
    assert(ai_permission_get_level(NULL) == AI_PERM_READ);
    assert(ai_permission_get_level("read_file") == AI_PERM_READ);
    assert(ai_permission_get_level("search_files") == AI_PERM_READ);
    assert(ai_permission_get_level("unknown_tool") == AI_PERM_READ);
    assert(ai_permission_get_level("shell_exec") == AI_PERM_WRITE);
    assert(ai_permission_get_level("apply_patch") == AI_PERM_WRITE);
    assert(ai_permission_get_level("create_note") == AI_PERM_WRITE);
    assert(ai_permission_get_level("save_doc") == AI_PERM_WRITE);
    assert(ai_permission_get_level("confirm_other") == AI_PERM_WRITE);
    assert(ai_permission_get_level("delete_user_memory") == AI_PERM_WRITE);
    assert(ai_permission_get_level("delete_file") == AI_PERM_SENSITIVE);
    assert(ai_permission_get_level("reset_account") == AI_PERM_SENSITIVE);
    assert(ai_permission_get_level("confirm_l3_skill") == AI_PERM_SENSITIVE);

    for (int lvl = AI_PERM_READ; lvl <= AI_PERM_SENSITIVE; lvl++) {
        assert(!ai_permission_role_allows(AI_USER_ROLE_GUEST, (ai_permission_level_t)lvl));
    }
    assert(ai_permission_role_allows(AI_USER_ROLE_VIEWER, AI_PERM_READ));
    assert(!ai_permission_role_allows(AI_USER_ROLE_VIEWER, AI_PERM_WRITE));
    assert(!ai_permission_role_allows(AI_USER_ROLE_VIEWER, AI_PERM_SENSITIVE));
    assert(ai_permission_role_allows(AI_USER_ROLE_STANDARD, AI_PERM_READ));
    assert(ai_permission_role_allows(AI_USER_ROLE_STANDARD, AI_PERM_WRITE));
    assert(!ai_permission_role_allows(AI_USER_ROLE_STANDARD, AI_PERM_SENSITIVE));
    assert(ai_permission_role_allows(AI_USER_ROLE_ADMIN, AI_PERM_READ));
    assert(ai_permission_role_allows(AI_USER_ROLE_ADMIN, AI_PERM_WRITE));
    assert(ai_permission_role_allows(AI_USER_ROLE_ADMIN, AI_PERM_SENSITIVE));
    assert(!ai_permission_role_allows((ai_user_role_t)99, AI_PERM_READ));
    printf("[PASS] permission level mapping and role matrix\n");
}

static void
test_permission_role_overrides(void)
{
    assert(ai_permission_get_user_role(0) == AI_USER_ROLE_GUEST);
    assert(ai_permission_get_user_role(-5) == AI_USER_ROLE_GUEST);
    ai_permission_set_user_role(0, AI_USER_ROLE_ADMIN);
    assert(ai_permission_get_user_role(0) == AI_USER_ROLE_GUEST);

    const int64_t uid = 990001;
    ai_permission_set_user_role(uid, AI_USER_ROLE_VIEWER);
    assert(ai_permission_get_user_role(uid) == AI_USER_ROLE_VIEWER);
    assert(ai_permission_check(uid, AI_PERM_READ));
    assert(!ai_permission_check(uid, AI_PERM_WRITE));
    assert(!ai_permission_check(uid, AI_PERM_SENSITIVE));

    ai_permission_set_user_role(uid, AI_USER_ROLE_STANDARD);
    assert(ai_permission_get_user_role(uid) == AI_USER_ROLE_STANDARD);
    assert(ai_permission_check(uid, AI_PERM_READ));
    assert(ai_permission_check(uid, AI_PERM_WRITE));
    assert(!ai_permission_check(uid, AI_PERM_SENSITIVE));

    ai_permission_set_user_role(uid, AI_USER_ROLE_ADMIN);
    assert(ai_permission_check(uid, AI_PERM_SENSITIVE));
    ai_permission_set_user_role(uid, AI_USER_ROLE_GUEST);
    assert(!ai_permission_check(uid, AI_PERM_READ));
    printf("[PASS] runtime user role overrides and permission checks\n");
}

int
main(void)
{
    test_model_resolution_and_list();
    test_permission_levels();
    test_permission_role_overrides();
    printf("ALL ai-model-policy tests PASSED\n");
    return 0;
}
