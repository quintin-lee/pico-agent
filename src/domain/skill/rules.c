#include "domain/skill/rules.h"
#include <ctype.h>
#include <string.h>
#include <stdio.h>

int
mf_skill_validate_name(const char* name)
{
    if (!name || name[0] == '\0') {
        return -1;
    }
    size_t len = strlen(name);
    if (len >= 64) {
        return -1;
    }
    if (name[0] == '-' || name[len - 1] == '-') {
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (c == '-') {
            if (i > 0 && name[i - 1] == '-') {
                return -1; // consecutive hyphens
            }
        } else if (!islower((unsigned char)c) && !isdigit((unsigned char)c)) {
            return -1;     // must be lowercase a-z or 0-9
        }
    }
    return 0;
}

int
mf_skill_validate_exec_path(const char* path)
{
    if (!path || path[0] == '\0') {
        return 0;  // empty path allowed (pure L2 skill)
    }
    if (path[0] == '/') {
        return -1; // absolute path rejected
    }
    if (strstr(path, "..") != NULL) {
        return -1; // directory traversal rejected
    }
    for (const unsigned char* p = (const unsigned char*)path; *p; p++) {
        if (*p == '\\' || *p < 0x20 || *p == 0x7f) {
            return -1; // backslash or control chars rejected
        }
    }
    return 0;
}

int
mf_skill_validate(const mf_skill_t* skill, char* err_buf, size_t err_size)
{
    if (!skill) {
        if (err_buf && err_size > 0) {
            snprintf(err_buf, err_size, "Skill cannot be NULL");
        }
        return -1;
    }
    if (mf_skill_validate_name(skill->name) != 0) {
        if (err_buf && err_size > 0) {
            snprintf(err_buf,
                     err_size,
                     "Skill name must be a valid kebab-case string (lowercase letters, digits and single hyphens, length 1-64)");
        }
        return -1;
    }
    if (skill->description[0] == '\0') {
        if (err_buf && err_size > 0) {
            snprintf(err_buf, err_size, "Skill description must not be empty");
        }
        return -1;
    }
    if (mf_skill_validate_exec_path(skill->exec_cfg.path) != 0) {
        if (err_buf && err_size > 0) {
            snprintf(err_buf, err_size, "Invalid script path; directory traversal or absolute paths are forbidden");
        }
        return -1;
    }
    if (skill->exec_cfg.path[0] != '\0') {
        const char* r = skill->exec_cfg.root;
        if (r[0] != '\0') {
            if (strcmp(r, "/") == 0 || strstr(r, "..") != NULL || strpbrk(r, "\r\n") != NULL) {
                if (err_buf && err_size > 0) {
                    snprintf(err_buf, err_size, "Invalid skill working root exec_root");
                }
                return -1;
            }
        }
    }
    if (skill->exec_cfg.timeout_ms != 0 &&
        (skill->exec_cfg.timeout_ms < 100 || skill->exec_cfg.timeout_ms > 60000)) {
        if (err_buf && err_size > 0) {
            snprintf(err_buf, err_size, "timeout_ms must be in the range 100..60000 milliseconds");
        }
        return -1;
    }
    if (skill->exec_cfg.max_output_bytes != 0 &&
        (skill->exec_cfg.max_output_bytes < 1024 || skill->exec_cfg.max_output_bytes > 1048576)) {
        if (err_buf && err_size > 0) {
            snprintf(err_buf, err_size, "max_output_bytes must be in the range 1024..1048576 bytes");
        }
        return -1;
    }
    return 0;
}
