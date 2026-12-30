#include "services/ai/coding/hooks/coding_hooks_priv.h"
#include "services/ai/coding/hooks/coding_plugin_hooks.h"

#include "csilk/csilk.h"

#include <fnmatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static pthread_mutex_t   s_hooks_lock = PTHREAD_MUTEX_INITIALIZER;
static ai_coding_hooks_t s_hooks;
static atomic_bool       s_hooks_enabled = true;

void
coding_hooks_set(const ai_coding_hooks_t* hooks)
{
    pthread_mutex_lock(&s_hooks_lock);
    if (hooks) {
        s_hooks = *hooks;
    } else {
        memset(&s_hooks, 0, sizeof(s_hooks));
    }
    pthread_mutex_unlock(&s_hooks_lock);
}

void
coding_hooks_set_with_plugins(const ai_coding_hooks_t* hooks)
{
    ai_coding_hooks_t merged;
    memset(&merged, 0, sizeof(merged));
    const char* env = getenv("PICO_AGENT_HOME");
    char        home[1024];
    if (env && env[0]) {
        snprintf(home, sizeof(home), "%s", env);
    } else {
        const char* h = getenv("HOME");
        if (h && h[0]) {
            snprintf(home, sizeof(home), "%s/.pico-agent", h);
        } else {
            home[0] = '\0';
        }
    }
    if (home[0]) {
        coding_plugin_hook_trust_ensure_migrated(home);
    }
    if (home[0] && coding_plugin_hooks_resolve(home, hooks, &merged)) {
        coding_hooks_set(&merged);
        return;
    }
    coding_hooks_set(hooks);
}

void
coding_hooks_get(ai_coding_hooks_t* out)
{
    if (!out) {
        return;
    }
    pthread_mutex_lock(&s_hooks_lock);
    *out = s_hooks;
    pthread_mutex_unlock(&s_hooks_lock);
}

void
coding_hooks_clear(void)
{
    pthread_mutex_lock(&s_hooks_lock);
    memset(&s_hooks, 0, sizeof(s_hooks));
    pthread_mutex_unlock(&s_hooks_lock);
}

void
coding_hooks_set_enabled(bool enabled)
{
    atomic_store(&s_hooks_enabled, enabled);
}

bool
coding_hooks_is_enabled(void)
{
    return atomic_load(&s_hooks_enabled);
}

size_t
coding_hooks_total_count(void)
{
    pthread_mutex_lock(&s_hooks_lock);
    size_t n = s_hooks.pre_tool_use_count + s_hooks.post_tool_use_count + s_hooks.stop_count +
               s_hooks.pre_compact_count + s_hooks.post_compact_count +
               s_hooks.session_start_count + s_hooks.session_end_count +
               s_hooks.user_prompt_submit_count + s_hooks.subagent_start_count +
               s_hooks.subagent_stop_count + s_hooks.permission_request_count +
               s_hooks.notification_count + s_hooks.elicitation_count;
    pthread_mutex_unlock(&s_hooks_lock);
    return n;
}

bool
coding_hooks_matcher_matches(const char* matcher, const char* target)
{
    if (!matcher || !matcher[0] || strcmp(matcher, "*") == 0) {
        return true;
    }
    if (!target || !target[0]) {
        return false;
    }
    const char* p = matcher;
    while (*p) {
        const char* bar = strchr(p, '|');
        size_t      len = bar ? (size_t)(bar - p) : strlen(p);
        while (len > 0 && (*p == ' ' || *p == '\t')) {
            p++;
            len--;
        }
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) {
            len--;
        }
        if (len > 0 && len < 128) {
            char tok[128];
            memcpy(tok, p, len);
            tok[len] = '\0';
            if (strcmp(tok, "*") == 0 || fnmatch(tok, target, 0) == 0) {
                return true;
            }
        }
        if (!bar) {
            break;
        }
        p = bar + 1;
    }
    return false;
}

bool
coding_hooks_append_context_line(char** dst, const char* addition)
{
    if (!dst || !addition || !addition[0]) {
        return false;
    }
    size_t alen = strlen(addition);
    if (!*dst || !(*dst)[0]) {
        free(*dst);
        *dst = strdup(addition);
        return (*dst != NULL);
    }
    size_t olen = strlen(*dst);
    char*  nb = (char*)realloc(*dst, olen + 1 + alen + 1);
    if (!nb) {
        return false;
    }
    nb[olen] = '\n';
    memcpy(nb + olen + 1, addition, alen + 1);
    *dst = nb;
    return true;
}

bool
coding_hooks_parse_json_stdout(const char* stdout_text,
                               bool*       out_blocked,
                               char*       reason_buf,
                               size_t      reason_cap,
                               char**      out_updated_input_json,
                               char**      out_extra_context)
{
    if (out_blocked) {
        *out_blocked = false;
    }
    if (!stdout_text || stdout_text[0] != '{') {
        return false;
    }
    csilk_json_t* obj = csilk_json_parse(stdout_text);
    if (!obj || !csilk_json_is_object(obj)) {
        csilk_json_free(obj);
        return false;
    }

    const char*         dec = csilk_json_get_string(obj, "decision");
    const csilk_json_t* cont = csilk_json_get(obj, "continue");
    bool                blocked = false;
    if (dec && (strcasecmp(dec, "block") == 0 || strcasecmp(dec, "deny") == 0)) {
        blocked = true;
    }
    if (cont && csilk_json_is_bool(cont) && !csilk_json_bool_value(cont)) {
        blocked = true;
    }
    if (out_blocked) {
        *out_blocked = blocked;
    }
    if (blocked && reason_buf && reason_cap > 0) {
        const char* r = csilk_json_get_string(obj, "reason");
        if (!r || !r[0]) {
            r = csilk_json_get_string(obj, "stopReason");
        }
        if (r && r[0]) {
            snprintf(reason_buf, reason_cap, "%s", r);
        }
    }

    if (out_updated_input_json) {
        const csilk_json_t* ui = csilk_json_get(obj, "updatedInput");
        if (ui && csilk_json_is_object(ui)) {
            char* serialized = csilk_json_serialize(ui, NULL);
            if (serialized) {
                free(*out_updated_input_json);
                *out_updated_input_json = serialized;
            }
        }
    }

    if (out_extra_context) {
        const char* ctx = csilk_json_get_string(obj, "additionalContext");
        if (!ctx || !ctx[0]) {
            ctx = csilk_json_get_string(obj, "systemMessage");
        }
        if (ctx && ctx[0]) {
            (void)coding_hooks_append_context_line(out_extra_context, ctx);
        }
    }

    csilk_json_free(obj);
    return true;
}

bool
coding_hooks_snapshot_if_enabled(ai_coding_hooks_t* out_snap)
{
    if (!out_snap || !atomic_load(&s_hooks_enabled)) {
        return false;
    }
    pthread_mutex_lock(&s_hooks_lock);
    *out_snap = s_hooks;
    pthread_mutex_unlock(&s_hooks_lock);
    return true;
}
