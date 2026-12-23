#include "application/skill/usecases.h"
#include "infrastructure/repositories/skill_repo_impl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MF_SKILL_IMPORT_MAX_BYTES (256 * 1024)

int
skill_usecase_import_markdown(csilk_db_pool_t* pool, int64_t user_id, const char* md_content, int64_t* out_id)
{
    if (!pool || !md_content) {
        return -1;
    }
    size_t content_len = strlen(md_content);
    if (content_len == 0 || content_len > MF_SKILL_IMPORT_MAX_BYTES) {
        return 1002;
    }

    // Parse YAML frontmatter: must start with "---\n" or "---\r\n"
    if (strncmp(md_content, "---", 3) != 0) {
        return 1002; // invalid format
    }
    const char* start = md_content + 3;
    while (*start == '\r' || *start == '\n') {
        start++;
    }

    const char* end = strstr(start, "\n---");
    if (!end) {
        end = strstr(start, "\r\n---");
    }
    if (!end) {
        return 1002; // no closing frontmatter
    }

    size_t fm_len = (size_t)(end - start);
    char*  fm = malloc(fm_len + 1);
    if (!fm) {
        return -1;
    }
    memcpy(fm, start, fm_len);
    fm[fm_len] = '\0';

    // Move past the closing --- line only (never strip leading '-' from body lists)
    const char* body = end + (end[0] == '\r' ? 5 : 4);
    while (*body == '-' || *body == ' ' || *body == '\t') {
        body++;
    }
    while (*body == '\r' || *body == '\n') {
        body++;
    }

    mf_skill_create_dto_t dto = {0};
    dto.enabled = 1;
    strncpy(dto.category, "general", sizeof(dto.category) - 1);
    dto.instructions_l2 = body;

    // Line-by-line simple YAML key: value parser (thread-safe strtok_r)
    char* saveptr = NULL;
    char* line = strtok_r(fm, "\n", &saveptr);
    while (line) {
        while (*line == ' ' || *line == '\t' || *line == '\r') {
            line++;
        }
        char* colon = strchr(line, ':');
        if (colon) {
            *colon = '\0';
            char* key = line;
            char* val = colon + 1;
            while (*val == ' ' || *val == '\t') {
                val++;
            }
            // Strip trailing \r / quotes
            size_t vlen = strlen(val);
            while (vlen > 0 && (val[vlen - 1] == '\r' || val[vlen - 1] == ' ' ||
                                val[vlen - 1] == '"' || val[vlen - 1] == '\'')) {
                val[vlen - 1] = '\0';
                vlen--;
            }
            if (*val == '"' || *val == '\'') {
                val++;
            }

            if (strcmp(key, "name") == 0) {
                strncpy(dto.name, val, sizeof(dto.name) - 1);
            } else if (strcmp(key, "description") == 0) {
                strncpy(dto.description, val, sizeof(dto.description) - 1);
            } else if (strcmp(key, "license") == 0) {
                strncpy(dto.license, val, sizeof(dto.license) - 1);
            } else if (strcmp(key, "compatibility") == 0) {
                strncpy(dto.compatibility, val, sizeof(dto.compatibility) - 1);
            } else if (strcmp(key, "category") == 0) {
                strncpy(dto.category, val, sizeof(dto.category) - 1);
            } else if (strcmp(key, "tags") == 0) {
                strncpy(dto.tags, val, sizeof(dto.tags) - 1);
            }
        }
        line = strtok_r(NULL, "\n", &saveptr);
    }
    free(fm);

    return skill_usecase_create(pool, user_id, &dto, out_id);
}

static size_t
yaml_append_escaped(char* dst, size_t cap, const char* src)
{
    if (!dst || cap == 0) {
        return 0;
    }
    size_t j = 0;
    if (src) {
        for (size_t i = 0; src[i] != '\0' && j + 1 < cap; i++) {
            unsigned char ch = (unsigned char)src[i];
            if (ch == '\\' || ch == '"') {
                if (j + 2 >= cap) {
                    break;
                }
                dst[j++] = '\\';
                dst[j++] = (char)ch;
            } else if (ch == '\n') {
                if (j + 2 >= cap) {
                    break;
                }
                dst[j++] = '\\';
                dst[j++] = 'n';
            } else if (ch == '\r') {
                if (j + 2 >= cap) {
                    break;
                }
                dst[j++] = '\\';
                dst[j++] = 'r';
            } else {
                dst[j++] = (char)ch;
            }
        }
    }
    dst[j] = '\0';
    return j;
}

int
skill_usecase_export_markdown(csilk_db_pool_t* pool, int64_t user_id, int64_t id, char** out_md)
{
    if (!pool || !out_md) {
        return -1;
    }
    *out_md = NULL;

    csilk_json_t* sk = skill_repo_get(pool, user_id, id);
    if (!sk) {
        return 1002;
    }

    const char* name = csilk_json_get_string(sk, "name");
    const char* desc = csilk_json_get_string(sk, "description");
    const char* lic = csilk_json_get_string(sk, "license");
    const char* comp = csilk_json_get_string(sk, "compatibility");
    const char* cat = csilk_json_get_string(sk, "category");
    const char* tags = csilk_json_get_string(sk, "tags");
    const char* l2 = csilk_json_get_string(sk, "instructions_l2");

    const char* raw_desc = desc ? desc : "";
    const char* raw_comp = (comp && comp[0]) ? comp : "pico-agent >= 1.0";
    const char* raw_lic = (lic && lic[0]) ? lic : "MIT";
    const char* raw_cat = (cat && cat[0]) ? cat : "general";
    const char* raw_tags = (tags && tags[0]) ? tags : "";
    size_t      esc_desc_cap = strlen(raw_desc) * 2 + 1;
    size_t      esc_comp_cap = strlen(raw_comp) * 2 + 1;
    size_t      esc_lic_cap = strlen(raw_lic) * 2 + 1;
    size_t      esc_cat_cap = strlen(raw_cat) * 2 + 1;
    size_t      esc_tags_cap = strlen(raw_tags) * 2 + 1;
    char*       esc_desc = malloc(esc_desc_cap);
    char*       esc_comp = malloc(esc_comp_cap);
    char*       esc_lic = malloc(esc_lic_cap);
    char*       esc_cat = malloc(esc_cat_cap);
    char*       esc_tags = malloc(esc_tags_cap);

    size_t est_size = 256 + (name ? strlen(name) : 0) + esc_desc_cap + esc_lic_cap +
                      esc_comp_cap + esc_cat_cap + esc_tags_cap + (l2 ? strlen(l2) : 0);
    char* buf = malloc(est_size);
    if (!esc_desc || !esc_comp || !esc_lic || !esc_cat || !esc_tags || !buf) {
        free(esc_desc);
        free(esc_comp);
        free(esc_lic);
        free(esc_cat);
        free(esc_tags);
        free(buf);
        csilk_json_free(sk);
        return -1;
    }
    yaml_append_escaped(esc_desc, esc_desc_cap, raw_desc);
    yaml_append_escaped(esc_comp, esc_comp_cap, raw_comp);
    yaml_append_escaped(esc_lic, esc_lic_cap, raw_lic);
    yaml_append_escaped(esc_cat, esc_cat_cap, raw_cat);
    yaml_append_escaped(esc_tags, esc_tags_cap, raw_tags);

    snprintf(buf,
             est_size,
             "---\n"
             "name: %s\n"
             "description: \"%s\"\n"
             "license: \"%s\"\n"
             "compatibility: \"%s\"\n"
             "category: \"%s\"\n"
             "tags: \"%s\"\n"
             "---\n\n"
             "%s",
             name ? name : "",
             esc_desc,
             esc_lic,
             esc_comp,
             esc_cat,
             esc_tags,
             l2 ? l2 : "");

    free(esc_desc);
    free(esc_comp);
    free(esc_lic);
    free(esc_cat);
    free(esc_tags);
    csilk_json_free(sk);
    *out_md = buf;
    return 0;
}
