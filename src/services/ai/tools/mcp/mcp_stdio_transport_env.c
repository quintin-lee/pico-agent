#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "services/ai/tools/mcp/mcp_stdio_transport_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char** environ;

/* PATH lookup: resolve a bare command name (no '/') to an absolute executable path. 0 on success / 1 if not found */
static int
resolve_exec_on_path(const char* prog, char* out, size_t out_sz)
{
    const char* path = getenv("PATH");
    if (!path) {
        path = "/usr/local/bin:/usr/bin:/bin";
    }
    /* Heap-copy PATH at its exact length: a fixed 1024B buffer silently truncated
     * long PATH values and dropped /usr/bin, making bare interpreter names
     * (python3/bash/node) unresolvable and execve fail with ENOENT. */
    char* path_copy = strdup(path);
    if (!path_copy) {
        return 1;
    }
    int found = 1;
    char* saveptr = NULL;
    for (char* tok = strtok_r(path_copy, ":", &saveptr); tok; tok = strtok_r(NULL, ":", &saveptr)) {
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", tok, prog) >= (int)sizeof(full)) {
            continue;
        }
        if (access(full, X_OK) == 0) {
            if (strlen(full) >= out_sz) {
                continue;
            }
            snprintf(out, out_sz, "%s", full);
            found = 0;
            break;
        }
    }
    free(path_copy);
    return found;
}

/* Parse command + args_json -> NULL-terminated argv array */
char**
mcp_stdio_build_argv(const mf_mcp_server_t* s, size_t* out_argc)
{
    /* command is like "node /path/script.js" (contains spaces, no shell metacharacters, validated by rules).
     * Tokenize by whitespace: argv[0] = executable, rest are args; then append args_json.
     * execve does no PATH lookup, so argv[0] must be an absolute path (resolve_exec). */
    char* stack_argv[64];
    int   argc = 0;
    char  cmd_copy[512];
    snprintf(cmd_copy, sizeof(cmd_copy), "%s", s->command);

    bool  truncated = false;
    char* saveptr = NULL;
    char* tok = strtok_r(cmd_copy, " \t", &saveptr);
    while (tok) {
        if (argc >= 40) {
            truncated = true;
            break;
        }
        stack_argv[argc++] = strdup(tok);
        if (!stack_argv[argc - 1]) {
            for (int k = 0; k < argc; k++) {
                free(stack_argv[k]);
            }
            return NULL;
        }
        tok = strtok_r(NULL, " \t", &saveptr);
    }
    if (argc == 0) {
        return NULL;
    }

    if (s->args_json[0]) {
        csilk_json_t* arr = csilk_json_parse(s->args_json);
        if (arr && csilk_json_is_array(arr)) {
            size_t n = csilk_json_array_size(arr);
            for (size_t i = 0; i < n; i++) {
                if (argc >= 40) {
                    truncated = true;
                    break;
                }
                const csilk_json_t* item = csilk_json_array_get(arr, i);
                if (item && csilk_json_is_string(item)) {
                    stack_argv[argc++] = strdup(csilk_json_string_value(item));
                    if (!stack_argv[argc - 1]) {
                        for (int k = 0; k < argc; k++) {
                            free(stack_argv[k]);
                        }
                        csilk_json_free(arr);
                        return NULL;
                    }
                }
            }
        }
        if (arr) {
            csilk_json_free(arr);
        }
    }
    stack_argv[argc] = NULL;

    if (truncated) {
        CSILK_LOG_W("MCP server '%s' command/args truncated to 40 arguments limit",
                    s->name[0] ? s->name : "unknown");
    }

    /* execve does no PATH lookup on argv[0], must resolve to an absolute path or ENOENT.
       Only use PATH resolution when argv[0] contains no '/' (bare command name). */
    if (argc > 0 && strchr(stack_argv[0], '/') == NULL) {
        char resolved[512];
        if (resolve_exec_on_path(stack_argv[0], resolved, sizeof(resolved)) == 0) {
            free(stack_argv[0]);
            stack_argv[0] = strdup(resolved);
            if (!stack_argv[0]) {
                for (int k = 0; k < argc; k++) {
                    free(stack_argv[k]);
                }
                return NULL;
            }
        }
    }

    /* Script files (.sh/.js/.py) directly execve via kernel shebang; after stdin dup2, bash's
       internal read reports "Bad file descriptor" and cannot read the response; must explicitly invoke
       with an interpreter prefix. On match, insert the interpreter at argv[0] and shift original argv[0]
       to argv[1] (only STDIO transport carries scripts; HTTP transport does not use the argv array,
       so this check has no side effects). */
    if (argc > 0) {
        const char* exec0 = stack_argv[0];
        size_t      ln = strlen(exec0);
        const char* interp = NULL;
        if (ln >= 3 && strcmp(exec0 + ln - 3, ".sh") == 0) {
            interp = "bash";
        } else if (ln >= 3 && strcmp(exec0 + ln - 3, ".js") == 0) {
            interp = "node";
        } else if (ln >= 3 && strcmp(exec0 + ln - 3, ".py") == 0) {
            interp = "python3";
        }
        if (interp) {
            /* execve does no PATH lookup; the interpreter must resolve to an absolute path or ENOENT. */
            char resolved[512];
            if (strchr(interp, '/') == NULL &&
                resolve_exec_on_path(interp, resolved, sizeof(resolved)) == 0) {
                interp = resolved;
            }
            char** shifted = malloc((argc + 2) * sizeof(char*));
            if (!shifted) {
                for (int i = 0; i < argc; i++) {
                    free(stack_argv[i]);
                }
                return NULL;
            }
            shifted[0] = strdup(interp);
            if (!shifted[0]) {
                free(shifted);
                for (int i = 0; i < argc; i++) {
                    free(stack_argv[i]);
                }
                return NULL;
            }
            for (int k = 0; k < argc; k++) {
                shifted[k + 1] = stack_argv[k];
            }
            shifted[argc + 1] = NULL;
            /* The interpreter must be argv[0] (execve target), original argv shifted to 1..argc.
               shifted already arranged [interp, orig0, ...]; copy back into stack_argv;
               heap-string ownership transfers to the result array and is freed uniformly at the end. */
            for (int k = 0; k < argc + 2; k++) {
                stack_argv[k] = shifted[k];
            }
            argc++;
            stack_argv[argc] = NULL;
            free(shifted);
        }
    }

    char** result = malloc((argc + 1) * sizeof(char*));
    if (!result) {
        for (int i = 0; i < argc; i++) {
            free(stack_argv[i]);
        }
        return NULL;
    }
    for (int i = 0; i <= argc; i++) {
        result[i] = stack_argv[i];
    }
    *out_argc = argc;
    return result;
}

/* Build a restricted redacted envp (filter sensitive keys, append custom KEY=VALUE validated against allow/deny lists when env_json non-empty) */
char**
mcp_stdio_build_envp(const mf_mcp_server_t* s, size_t* out_envc, size_t* out_basec)
{
    size_t env_total = 0;
    for (char** p = environ; *p; p++) {
        env_total++;
    }

    char** envp = malloc((env_total + 64 + 1) * sizeof(char*));
    if (!envp) {
        *out_envc = 0;
        if (out_basec) {
            *out_basec = 0;
        }
        return NULL;
    }

    size_t idx = 0;
    bool   has_npm_cache = false;
    for (char** p = environ; *p; p++) {
        if (!mf_mcp_is_sensitive_env(*p)) {
            if (strncmp(*p, "npm_config_cache=", 17) == 0 ||
                strncmp(*p, "NPM_CONFIG_CACHE=", 17) == 0) {
                has_npm_cache = true;
            }
            envp[idx++] = *p;
        }
    }
    if (!has_npm_cache) {
        /* Automatically inject a safe writable npm cache directory to prevent npx EACCES in containers without /home */
        if (access("/app/data", W_OK) == 0) {
            envp[idx++] = "npm_config_cache=/app/data/.npm";
        } else {
            envp[idx++] = "npm_config_cache=/tmp/.npm";
        }
    }
    size_t base_c = idx;
    if (out_basec) {
        *out_basec = base_c;
    }

    if (s && s->env_json[0]) {
        csilk_json_t* obj = csilk_json_parse(s->env_json);
        if (obj && csilk_json_is_object(obj)) {
            size_t obj_n = csilk_json_object_size(obj);
            for (size_t i = 0; i < obj_n && idx < env_total + 64; i++) {
                const char*         key = csilk_json_object_key(obj, i);
                const csilk_json_t* val = csilk_json_object_val(obj, i);
                if (key && val && csilk_json_is_string(val)) {
                    const char* val_str = csilk_json_string_value(val);
                    if (mf_mcp_env_key_is_blocked(key)) {
                        CSILK_LOG_W("mcp_client: blocked dangerous env_json key '%s'", key);
                        continue;
                    }
                    if (!val_str || strpbrk(val_str, "\r\n") != NULL) {
                        CSILK_LOG_W(
                            "mcp_client: blocked env_json key '%s' due to control characters", key);
                        continue;
                    }
                    char buf[512];
                    snprintf(buf, sizeof(buf), "%s=%s", key, val_str);
                    envp[idx++] = strdup(buf);
                }
            }
        }
        if (obj) {
            csilk_json_free(obj);
        }
    }

    envp[idx] = NULL;
    *out_envc = idx;
    return envp;
}

/* Free the malloc array returned by mcp_stdio_build_envp and custom-allocated strings */
void
mcp_stdio_free_envp(char** envp, size_t base_count, size_t total_count)
{
    if (!envp) {
        return;
    }
    for (size_t i = base_count; i < total_count; i++) {
        free(envp[i]);
    }
    free(envp);
}
