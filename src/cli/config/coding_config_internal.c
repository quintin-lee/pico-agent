#include "cli/config/coding_config_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/crypto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* Exec policy rules                                                          */
/* -------------------------------------------------------------------------- */

ai_exec_rule_action_t
pico_cfg_parse_rule_action(const char* s)
{
    if (!s) {
        return AI_EXEC_RULE_NONE;
    }
    if (strcasecmp(s, "allow") == 0) {
        return AI_EXEC_RULE_ALLOW;
    }
    if (strcasecmp(s, "prompt") == 0) {
        return AI_EXEC_RULE_PROMPT;
    }
    if (strcasecmp(s, "forbid") == 0 || strcasecmp(s, "deny") == 0) {
        return AI_EXEC_RULE_FORBID;
    }
    return AI_EXEC_RULE_NONE;
}

void
pico_cfg_add_extra_dir_unique(pico_coding_config_t* cfg, const char* dir)
{
    if (!cfg || !dir || !dir[0] || cfg->extra_writable_dir_count >= AI_MAX_EXTRA_WRITABLE_DIRS) {
        return;
    }
    for (size_t i = 0; i < cfg->extra_writable_dir_count; i++) {
        if (strcmp(cfg->extra_writable_dirs[i], dir) == 0) {
            return;
        }
    }
    snprintf(cfg->extra_writable_dirs[cfg->extra_writable_dir_count++],
             PATH_MAX,
             "%s",
             dir);
}

void
pico_cfg_add_or_replace_rule(pico_coding_config_t* cfg,
                    const char*           prefix,
                    ai_exec_rule_action_t action,
                    const char*           justification)
{
    if (!cfg || !prefix || !prefix[0] || action == AI_EXEC_RULE_NONE) {
        return;
    }
    for (size_t i = 0; i < cfg->exec_rule_count; i++) {
        if (strcmp(cfg->exec_rules[i].prefix, prefix) == 0) {
            cfg->exec_rules[i].action = action;
            if (justification && justification[0]) {
                snprintf(cfg->exec_rules[i].justification,
                         sizeof(cfg->exec_rules[i].justification),
                         "%s",
                         justification);
            }
            return;
        }
    }
    if (cfg->exec_rule_count < AI_MAX_EXEC_POLICY_RULES) {
        snprintf(cfg->exec_rules[cfg->exec_rule_count].prefix,
                 sizeof(cfg->exec_rules[0].prefix),
                 "%s",
                 prefix);
        cfg->exec_rules[cfg->exec_rule_count].action = action;
        if (justification && justification[0]) {
            snprintf(cfg->exec_rules[cfg->exec_rule_count].justification,
                     sizeof(cfg->exec_rules[0].justification),
                     "%s",
                     justification);
        } else {
            cfg->exec_rules[cfg->exec_rule_count].justification[0] = '\0';
        }
        cfg->exec_rule_count++;
    }
}

void
pico_cfg_apply_exec_rule(pico_coding_config_t* cfg,
                        const char*           prefix,
                        ai_exec_rule_action_t action,
                        const char*           justification,
                        bool                  restricted)
{
    if (restricted) {
        if (action == AI_EXEC_RULE_ALLOW) {
            cfg->workspace_trust_restricted = true;
            return;
        }
        for (size_t i = 0; i < cfg->exec_rule_count; i++) {
            if (prefix && strcmp(cfg->exec_rules[i].prefix, prefix) == 0 &&
                action < cfg->exec_rules[i].action) {
                cfg->workspace_trust_restricted = true;
                return;
            }
        }
    }
    pico_cfg_add_or_replace_rule(cfg, prefix, action, justification);
}

void
pico_cfg_load_rules_dir(pico_coding_config_t* cfg, const char* dir_path, bool restricted)
{
    if (!cfg || !dir_path || !dir_path[0]) {
        return;
    }
    ai_exec_policy_rule_t loaded[AI_MAX_EXEC_POLICY_RULES];
    size_t                n = coding_exec_policy_load_rules_dir(dir_path, loaded, AI_MAX_EXEC_POLICY_RULES);
    for (size_t i = 0; i < n; i++) {
        pico_cfg_apply_exec_rule(cfg, loaded[i].prefix, loaded[i].action, loaded[i].justification, restricted);
    }
}

/* -------------------------------------------------------------------------- */
/* Directory / file utilities                                                  */
/* -------------------------------------------------------------------------- */

int
pico_cfg_ensure_dir_recursive(const char* path)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) {
        return -1;
    }
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    return (mkdir(tmp, 0700) == 0 || errno == EEXIST) ? 0 : -1;
}

int
pico_cfg_write_json_file_atomic(const char* path, const csilk_json_t* obj)
{
    size_t len = 0;
    char*  s = csilk_json_serialize_pretty(obj, &len);
    if (!s) {
        return -1;
    }
    char tmp[PATH_MAX + 32];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path) >= (int)sizeof(tmp)) {
        OPENSSL_cleanse(s, len);
        free(s);
        return -1;
    }
    int fd = mkstemp(tmp);
    if (fd < 0) {
        OPENSSL_cleanse(s, len);
        free(s);
        return -1;
    }
    if (fchmod(fd, 0600) != 0) {
        close(fd);
        (void)unlink(tmp);
        OPENSSL_cleanse(s, len);
        free(s);
        return -1;
    }
    size_t off = 0;
    bool   ok = true;
    while (off < len) {
        ssize_t w = write(fd, s + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (w == 0) {
            ok = false;
            break;
        }
        off += (size_t)w;
    }
    OPENSSL_cleanse(s, len);
    free(s);
    if (!ok || close(fd) != 0 || rename(tmp, path) != 0) {
        if (!ok) close(fd);
        (void)unlink(tmp);
        return -1;
    }
    return 0;
}

void
pico_cfg_canonicalize_ws(const char* workspace_root, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!workspace_root || !workspace_root[0]) {
        return;
    }
    char resolved[PATH_MAX];
    if (realpath(workspace_root, resolved)) {
        snprintf(out, cap, "%s", resolved);
    } else {
        snprintf(out, cap, "%s", workspace_root);
    }
}
