#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <fnmatch.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* -------------------------------------------------------------------------- */
/* Child environment scrubbing (shell_environment_policy)                     */
/* -------------------------------------------------------------------------- */

extern char** environ;

static pthread_mutex_t       s_env_policy_lock = PTHREAD_MUTEX_INITIALIZER;
static ai_shell_env_policy_t s_env_policy;
static bool                  s_default_network_access = false;

void
coding_sandbox_set_default_network_access(bool allow_network)
{
    pthread_mutex_lock(&s_env_policy_lock);
    s_default_network_access = allow_network;
    pthread_mutex_unlock(&s_env_policy_lock);
}

bool
coding_sandbox_get_default_network_access(void)
{
    pthread_mutex_lock(&s_env_policy_lock);
    bool v = s_default_network_access;
    pthread_mutex_unlock(&s_env_policy_lock);
    return v;
}

void
coding_shell_env_policy_set(const ai_shell_env_policy_t* policy)
{
    pthread_mutex_lock(&s_env_policy_lock);
    if (policy) {
        s_env_policy = *policy;
    } else {
        memset(&s_env_policy, 0, sizeof(s_env_policy));
    }
    pthread_mutex_unlock(&s_env_policy_lock);
}

void
coding_shell_env_policy_get(ai_shell_env_policy_t* out)
{
    if (!out) {
        return;
    }
    pthread_mutex_lock(&s_env_policy_lock);
    *out = s_env_policy;
    pthread_mutex_unlock(&s_env_policy_lock);
}

void
coding_shell_env_policy_reset(void)
{
    pthread_mutex_lock(&s_env_policy_lock);
    memset(&s_env_policy, 0, sizeof(s_env_policy));
    pthread_mutex_unlock(&s_env_policy_lock);
}

bool
coding_shell_env_is_secret_key(const char* key)
{
    if (!key || !key[0]) {
        return false;
    }
    static const char* const k_exempt[] = {
        "KEYMAP",
        "GPG_TTY",
    };
    for (size_t i = 0; i < sizeof(k_exempt) / sizeof(k_exempt[0]); i++) {
        if (strcasecmp(key, k_exempt[i]) == 0) {
            return false;
        }
    }
    static const char* const k_secret_substrings[] = {
        "KEY",
        "SECRET",
        "TOKEN",
        "PASSWORD",
        "PASSWD",
        "CREDENTIAL",
        "PRIVATE",
        "AUTH",
        "COOKIE",
        "DSN",
        "BEARER",
        "DATABASE_URL",
        "REDIS_URL",
        "MONGO_URI",
        "MONGODB_URI",
        "AMQP_URL",
        "WEBHOOK",
        "PGPASSFILE",
        "NETRC",
        "KUBECONFIG",
        "DOCKER_CONFIG",
        "LD_PRELOAD",
        "LD_AUDIT",
        "GPG_AGENT_INFO",
        "SSH_AGENT_PID",
    };
    for (size_t i = 0; i < sizeof(k_secret_substrings) / sizeof(k_secret_substrings[0]); i++) {
        if (strcasestr(key, k_secret_substrings[i]) != NULL) {
            return true;
        }
    }
    return false;
}

static bool
env_key_matches_patterns(const char* key,
                         const char  patterns[AI_MAX_ENV_RULES][64],
                         size_t      count)
{
    for (size_t i = 0; i < count; i++) {
        if (!patterns[i][0]) {
            continue;
        }
        if (fnmatch(patterns[i], key, FNM_CASEFOLD) == 0) {
            return true;
        }
    }
    return false;
}

static bool
is_minimal_env_key(const char* key)
{
    static const char* const k_minimal[] = {
        "PATH", "HOME", "USER", "LOGNAME", "SHELL", "LANG", "TERM", "COLORTERM", "TMPDIR", "TZ",
    };
    if (strncmp(key, "LC_", 3) == 0) {
        return true;
    }
    for (size_t i = 0; i < sizeof(k_minimal) / sizeof(k_minimal[0]); i++) {
        if (strcmp(key, k_minimal[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool
env_list_set(char*** list_ptr, size_t* count_ptr, size_t* cap_ptr, const char* key, const char* val)
{
    size_t klen = strlen(key);
    size_t vlen = val ? strlen(val) : 0;
    char*  entry = (char*)malloc(klen + 1 + vlen + 1);
    if (!entry) {
        return false;
    }
    memcpy(entry, key, klen);
    entry[klen] = '=';
    if (vlen > 0) {
        memcpy(entry + klen + 1, val, vlen);
    }
    entry[klen + 1 + vlen] = '\0';

    for (size_t i = 0; i < *count_ptr; i++) {
        if (strncmp((*list_ptr)[i], key, klen) == 0 && (*list_ptr)[i][klen] == '=') {
            free((*list_ptr)[i]);
            (*list_ptr)[i] = entry;
            return true;
        }
    }
    if (*count_ptr + 2 > *cap_ptr) {
        size_t ncap = (*cap_ptr == 0) ? 32 : (*cap_ptr * 2);
        char** nl = (char**)realloc(*list_ptr, ncap * sizeof(char*));
        if (!nl) {
            free(entry);
            return false;
        }
        *list_ptr = nl;
        *cap_ptr = ncap;
    }
    (*list_ptr)[(*count_ptr)++] = entry;
    (*list_ptr)[*count_ptr] = NULL;
    return true;
}

char**
coding_shell_build_child_env(ai_sandbox_mode_t sandbox_mode)
{
    ai_shell_env_policy_t pol;
    coding_shell_env_policy_get(&pol);

    char** list = NULL;
    size_t count = 0;
    size_t cap = 0;
    bool   has_path = false;

    if (environ) {
        for (size_t i = 0; environ[i] != NULL; i++) {
            const char* eq = strchr(environ[i], '=');
            if (!eq || eq == environ[i]) {
                continue;
            }
            size_t klen = (size_t)(eq - environ[i]);
            char*  key = (char*)malloc(klen + 1);
            if (!key) {
                continue;
            }
            memcpy(key, environ[i], klen);
            key[klen] = '\0';

            bool keep = false;
            if (env_key_matches_patterns(key, pol.exclude, pol.exclude_count)) {
                keep = false;
            } else if (env_key_matches_patterns(key, pol.include, pol.include_count)) {
                keep = true;
            } else if (pol.mode == AI_ENV_POLICY_NONE) {
                keep = is_minimal_env_key(key);
            } else if (pol.mode == AI_ENV_POLICY_CORE &&
                       sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
                keep = !coding_shell_env_is_secret_key(key);
            } else {
                keep = true;
            }

            if (keep) {
                if (strcmp(key, "PATH") == 0) {
                    has_path = true;
                }
                env_list_set(&list, &count, &cap, key, eq + 1);
            }
            free(key);
        }
    }

    for (size_t i = 0; i < pol.set_count; i++) {
        if (pol.set_keys[i][0]) {
            if (strcmp(pol.set_keys[i], "PATH") == 0) {
                has_path = true;
            }
            env_list_set(&list, &count, &cap, pol.set_keys[i], pol.set_vals[i]);
        }
    }

    if (!has_path) {
        env_list_set(&list, &count, &cap, "PATH", "/usr/local/bin:/usr/bin:/bin");
    }

    if (!list) {
        list = (char**)calloc(1, sizeof(char*));
    }
    return list;
}

void
coding_shell_free_child_env(char** envp)
{
    if (!envp) {
        return;
    }
    for (size_t i = 0; envp[i] != NULL; i++) {
        free(envp[i]);
    }
    free(envp);
}
