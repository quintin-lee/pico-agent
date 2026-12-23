#include "application/skill/usecases.h"
#include "application/auth/usecases.h"
#include "domain/skill/entity.h"
#include "domain/skill/rules.h"
#include "infrastructure/repositories/skill_repo_impl.h"
#include "csilk/drivers/ai/skill.h"
#include "common/db.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool
skill_env_key_blocked(const char* key, size_t key_len)
{
    if (!key || key_len == 0) {
        return true;
    }
    static const char* const k_blocked_exact[] = {
        "LD_PRELOAD",   "LD_LIBRARY_PATH", "LD_AUDIT",    "LD_DEBUG", "PATH", "IFS",
        "BASH_ENV",     "ENV",             "NODE_OPTIONS", "PYTHONSTARTUP", "PYTHONPATH", NULL};
    for (int i = 0; k_blocked_exact[i]; i++) {
        size_t blen = strlen(k_blocked_exact[i]);
        if (key_len == blen && strncasecmp(key, k_blocked_exact[i], blen) == 0) {
            return true;
        }
    }
    if (key_len >= 5 && strncasecmp(key, "DYLD_", 5) == 0) {
        return true;
    }
    if (key_len >= 3 && strncasecmp(key, "LD_", 3) == 0) {
        return true;
    }
    return false;
}

static char*
sanitize_skill_env(const char* def_env)
{
    if (!def_env || !def_env[0]) {
        return NULL;
    }
    size_t len = strlen(def_env);
    char*  out = (char*)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    size_t      out_pos = 0;
    const char* p = def_env;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        const char* start = p;
        while (*p && !isspace((unsigned char)*p)) {
            p++;
        }
        size_t      tok_len = (size_t)(p - start);
        const char* eq = memchr(start, '=', tok_len);
        if (!eq || eq == start) {
            continue;
        }
        size_t key_len = (size_t)(eq - start);
        if (skill_env_key_blocked(start, key_len)) {
            continue;
        }
        if (out_pos > 0) {
            out[out_pos++] = ' ';
        }
        memcpy(out + out_pos, start, tok_len);
        out_pos += tok_len;
    }
    if (out_pos == 0) {
        free(out);
        return NULL;
    }
    out[out_pos] = '\0';
    return out;
}

/* --- Use Cases Implementations --- */

int
skill_usecase_list_paged(csilk_db_pool_t*          pool,
                         int64_t        user_id,
                         const char*    category,
                         int            enabled_only,
                         int64_t        page,
                         int64_t        page_size,
                         csilk_json_t** out_data,
                         int64_t*       out_total)
{
    if (!pool || !out_data) {
        if (out_total) {
            *out_total = 0;
        }
        return -1;
    }
    *out_data = skill_repo_list_paged(
        pool, user_id, category, enabled_only, page, page_size, out_total);
    return (*out_data != NULL) ? 0 : -1;
}

int
skill_usecase_list(
    csilk_db_pool_t* pool, int64_t user_id, const char* category, int enabled_only, csilk_json_t** out_data)
{
    return skill_usecase_list_paged(pool, user_id, category, enabled_only, 1, 500, out_data, NULL);
}

int
skill_usecase_get(csilk_db_pool_t* pool, int64_t user_id, int64_t id, csilk_json_t** out_data)
{
    if (!pool || !out_data) {
        return -1;
    }
    *out_data = skill_repo_get(pool, user_id, id);
    return (*out_data != NULL) ? 0 : 1; // 0 found, 1 not found
}

int
skill_usecase_create(csilk_db_pool_t* pool, int64_t user_id, const mf_skill_create_dto_t* dto, int64_t* out_id)
{
    if (!pool || !dto) {
        return -1;
    }

    mf_skill_t sk = {0};
    snprintf(sk.name, sizeof(sk.name), "%s", dto->name);
    snprintf(sk.description, sizeof(sk.description), "%s", dto->description);
    snprintf(sk.license, sizeof(sk.license), "%s", dto->license);
    snprintf(sk.compatibility, sizeof(sk.compatibility), "%s", dto->compatibility);
    snprintf(sk.category, sizeof(sk.category), "%s", dto->category[0] ? dto->category : "general");
    snprintf(sk.tags, sizeof(sk.tags), "%s", dto->tags);
    sk.enabled = dto->enabled;
    sk.instructions_l2 = (char*)(dto->instructions_l2 ? dto->instructions_l2 : "");
    sk.backend = dto->backend;
    memcpy(&sk.exec_cfg, &dto->exec_cfg, sizeof(mf_skill_exec_cfg_t));
    sk.is_builtin = dto->is_builtin;

    if (sk.exec_cfg.path[0] != '\0' && !auth_usecase_is_instance_admin(pool, user_id)) {
        return 1004;
    }

    char err[256] = {0};
    if (mf_skill_validate(&sk, err, sizeof(err)) != 0) {
        return 1002; // validation error
    }

    csilk_json_t* exist = skill_repo_get_by_name(pool, user_id, sk.name);
    if (exist) {
        csilk_json_free(exist);
        return 1004; // duplicate name
    }

    int64_t id = skill_repo_insert(pool, user_id, &sk);
    if (id <= 0) {
        return -1;
    }
    if (out_id) {
        *out_id = id;
    }
    return 0;
}

int
skill_usecase_update(csilk_db_pool_t* pool, int64_t user_id, int64_t id, const mf_skill_update_dto_t* dto)
{
    if (!pool || !dto) {
        return -1;
    }

    csilk_json_t* existing = skill_repo_get(pool, user_id, id);
    if (!existing) {
        return 1002; // not found
    }

    mf_skill_t  sk = {0};
    const char* name = csilk_json_get_string(existing, "name");
    if (name) {
        strncpy(sk.name, name, sizeof(sk.name) - 1);
    }
    int existing_enabled = (int)db_get_int(existing, "enabled");
    csilk_json_free(existing);

    snprintf(sk.description, sizeof(sk.description), "%s", dto->description);
    snprintf(sk.license, sizeof(sk.license), "%s", dto->license);
    snprintf(sk.compatibility, sizeof(sk.compatibility), "%s", dto->compatibility);
    snprintf(sk.category, sizeof(sk.category), "%s", dto->category[0] ? dto->category : "general");
    snprintf(sk.tags, sizeof(sk.tags), "%s", dto->tags);
    sk.enabled = dto->has_enabled ? (dto->enabled ? 1 : 0) : existing_enabled;
    sk.instructions_l2 = (char*)(dto->instructions_l2 ? dto->instructions_l2 : "");
    sk.backend = dto->backend;
    memcpy(&sk.exec_cfg, &dto->exec_cfg, sizeof(mf_skill_exec_cfg_t));

    if (sk.exec_cfg.path[0] != '\0' && !auth_usecase_is_instance_admin(pool, user_id)) {
        return 1004;
    }

    char err[256] = {0};
    if (mf_skill_validate(&sk, err, sizeof(err)) != 0) {
        return 1002;
    }

    return (skill_repo_update(pool, user_id, id, &sk) == 0) ? 0 : -1;
}

int
skill_usecase_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id)
{
    if (!pool) {
        return -1;
    }
    return (skill_repo_delete(pool, user_id, id) == 0) ? 0 : -1;
}

int
skill_usecase_toggle(csilk_db_pool_t* pool, int64_t user_id, int64_t id, int enabled)
{
    if (!pool) {
        return -1;
    }
    return (skill_repo_toggle(pool, user_id, id, enabled) == 0) ? 0 : -1;
}

int
skill_usecase_test_execute(
    csilk_db_pool_t* pool, int64_t user_id, int64_t id, const char* args, csilk_json_t** out_res)
{
    if (!pool || !out_res) {
        return -1;
    }
    *out_res = NULL;

    csilk_json_t* sk = skill_repo_get(pool, user_id, id);
    if (!sk) {
        return 1002; // not found
    }

    const char* path = csilk_json_get_string(sk, "exec_path");
    const char* root = csilk_json_get_string(sk, "exec_root");
    const char* def_args = csilk_json_get_string(sk, "exec_args");
    const char* def_env = csilk_json_get_string(sk, "exec_env");
    const char* name = csilk_json_get_string(sk, "name");
    const char* desc = csilk_json_get_string(sk, "description");
    const char* l2 = csilk_json_get_string(sk, "instructions_l2");
    int         timeout = db_get_int(sk, "timeout_ms");
    int         max_out = db_get_int(sk, "max_output_bytes");

    csilk_json_t* res = csilk_json_object();

    if (path && path[0] != '\0') {
        if (!auth_usecase_is_instance_admin(pool, user_id)) {
            csilk_json_free(res);
            csilk_json_free(sk);
            return 1004;
        }
        if (mf_skill_validate_exec_path(path) != 0 || !root || !root[0] || strcmp(root, "/") == 0) {
            csilk_json_free(res);
            csilk_json_free(sk);
            return 1002;
        }
        char real_root[PATH_MAX] = {0};
        if (!realpath(root, real_root) || strcmp(real_root, "/") == 0) {
            csilk_json_free(res);
            csilk_json_free(sk);
            return 1002;
        }
        char candidate[PATH_MAX * 2] = {0};
        snprintf(candidate, sizeof(candidate), "%s/%s", real_root, path);
        char   real_script[PATH_MAX] = {0};
        size_t rlen = strlen(real_root);
        if (!realpath(candidate, real_script) || strncmp(real_script, real_root, rlen) != 0 ||
            real_script[rlen] != '/') {
            csilk_json_free(res);
            csilk_json_free(sk);
            return 1002;
        }
        const char* rel_script = real_script + rlen + 1;
        int         eff_timeout = timeout > 0 ? timeout : 5000;
        if (eff_timeout < 100) {
            eff_timeout = 100;
        } else if (eff_timeout > 60000) {
            eff_timeout = 60000;
        }
        int eff_max_out = max_out > 0 ? max_out : 65536;
        if (eff_max_out < 1024) {
            eff_max_out = 1024;
        } else if (eff_max_out > 1048576) {
            eff_max_out = 1048576;
        }
        // L3 script execution
        csilk_skill_meta_t meta = {0};
        if (name) {
            snprintf(meta.name, sizeof(meta.name), "%s", name);
        }
        /* csilk_ai_skill_new requires non-empty description without '<' or '>' */
        if (desc && desc[0] != '\0') {
            snprintf(meta.description, sizeof(meta.description), "%s", desc);
            for (char* p = meta.description; *p; p++) {
                if (*p == '<') {
                    *p = '(';
                } else if (*p == '>') {
                    *p = ')';
                }
            }
        } else {
            snprintf(meta.description, sizeof(meta.description), "%s", "pico-agent L3 skill");
        }
        csilk_ai_skill_t* csk = csilk_ai_skill_new(&meta, CSILK_SKILL_LOCAL, NULL, NULL);
        if (csk) {
            char* norm_env = sanitize_skill_env(def_env);

            char*       combined_args = NULL;
            const char* eff_args = NULL;
            if (def_args && def_args[0] != '\0' && args && args[0] != '\0') {
                size_t alen = strlen(def_args) + strlen(args) + 2;
                combined_args = malloc(alen);
                if (combined_args) {
                    snprintf(combined_args, alen, "%s %s", def_args, args);
                    eff_args = combined_args;
                } else {
                    eff_args = args;
                }
            } else if (args && args[0] != '\0') {
                eff_args = args;
            } else if (def_args && def_args[0] != '\0') {
                eff_args = def_args;
            }

            csilk_skill_exec_cfg_t cfg = {.root = real_root,
                                          .timeout_ms = eff_timeout,
                                          .max_output_bytes = eff_max_out,
                                          .env = norm_env,
                                          .sandbox_flags = CSILK_SKILL_SANDBOX_FULL};
            csilk_ai_skill_set_exec_cfg(csk, &cfg);
            char* exec_out = NULL;
            int   rc = csilk_skill_exec_local(csk, rel_script, eff_args, 0, &exec_out);
            csilk_ai_skill_free(csk);
            free(norm_env);
            free(combined_args);

            csilk_json_add_string(res, "status", rc == 0 ? "success" : "failed");
            csilk_json_add_string(res, "mode", "l3");
            csilk_json_add_string(res, "skill_name", name ? name : "");
            csilk_json_add_number(res, "rc", rc);
            if (exec_out) {
                csilk_json_t* parsed = csilk_json_parse(exec_out);
                if (parsed) {
                    csilk_json_add_object(res, "exec_result", parsed);
                } else {
                    csilk_json_add_string(res, "output", exec_out);
                }
                free(exec_out);
            }
        } else {
            csilk_json_add_string(res, "status", "failed");
            csilk_json_add_string(res, "mode", "l3");
            csilk_json_add_string(res, "skill_name", name ? name : "");
            csilk_json_add_number(res, "rc", -1);
            csilk_json_add_string(res, "error", "Failed to initialize L3 skill runtime");
        }
    } else {
        // Pure L2 Prompt Inspection
        csilk_json_add_string(res, "status", "success");
        csilk_json_add_string(res, "mode", "l2");
        csilk_json_add_string(res, "skill_name", name ? name : "");
        csilk_json_add_bool(res, "valid", true);
        size_t l2_len = l2 ? strlen(l2) : 0;
        csilk_json_add_number(res, "char_count", (double)l2_len);
        csilk_json_add_number(res, "token_estimate", (double)(l2_len / 4 + 1));
        csilk_json_add_string(res, "instructions", l2 ? l2 : "");
        csilk_json_add_string(res, "instructions_preview", l2 ? l2 : "");
    }

    csilk_json_free(sk);
    *out_res = res;
    return 0;
}
