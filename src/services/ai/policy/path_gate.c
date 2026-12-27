/**
 * @file path_gate.c
 * @brief Fine-grained path/command approval gates (P1-3).
 *
 * Forces a secondary confirmation when a tool call would read a sensitive/secret
 * file, write outside the workspace, escape the workspace via '..', or run an
 * out-of-workspace / unresolvable shell delete. Complements (never weakens) the
 * bwrap/Landlock sandbox.
 */
#include "services/ai/policy/path_gate.h"
#include "services/ai/policy/path_gate_priv.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define PG_MAX_GRANTS 256
#define PG_KEY_MAX (PATH_MAX + 256)

/* ------------------------------------------------------------------ */
/* "Always" grant cache (per-process, in-session)                      */
/* ------------------------------------------------------------------ */

static pthread_mutex_t s_pg_lock = PTHREAD_MUTEX_INITIALIZER;
static char            s_pg_grants[PG_MAX_GRANTS][PG_KEY_MAX];
static size_t          s_pg_grant_count = 0;

static void
pg_make_key(const char* ws, const char* dir, char* out, size_t out_sz)
{
    snprintf(out, out_sz, "%s\x1f%s", ws ? ws : "", dir ? dir : "");
}

bool
ai_path_gate_dir_granted(const char* ws, const char* dir)
{
    if (!dir || !dir[0]) {
        return false;
    }
    char key[PG_KEY_MAX];
    pg_make_key(ws, dir, key, sizeof(key));
    bool found = false;
    pthread_mutex_lock(&s_pg_lock);
    for (size_t i = 0; i < s_pg_grant_count; i++) {
        if (strcmp(s_pg_grants[i], key) == 0) {
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&s_pg_lock);
    return found;
}

void
ai_path_gate_grant_dir(const char* ws, const char* dir)
{
    if (!dir || !dir[0]) {
        return;
    }
    char key[PG_KEY_MAX];
    pg_make_key(ws, dir, key, sizeof(key));
    pthread_mutex_lock(&s_pg_lock);
    for (size_t i = 0; i < s_pg_grant_count; i++) {
        if (strcmp(s_pg_grants[i], key) == 0) {
            pthread_mutex_unlock(&s_pg_lock);
            return;
        }
    }
    if (s_pg_grant_count < PG_MAX_GRANTS) {
        snprintf(s_pg_grants[s_pg_grant_count], PG_KEY_MAX, "%s", key);
        s_pg_grant_count++;
    }
    pthread_mutex_unlock(&s_pg_lock);
}

void
ai_path_gate_clear_grants(void)
{
    pthread_mutex_lock(&s_pg_lock);
    s_pg_grant_count = 0;
    pthread_mutex_unlock(&s_pg_lock);
}

/* ------------------------------------------------------------------ */
/* Sensitive path detection                                            */
/* ------------------------------------------------------------------ */

static bool
pg_basename_is(const char* base, const char* const* list, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (strcasecmp(base, list[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool
pg_ends_with(const char* s, const char* suffix)
{
    size_t ls = strlen(s), lf = strlen(suffix);
    return ls >= lf && strcmp(s + ls - lf, suffix) == 0;
}

static bool
pg_contains_ci(const char* hay, const char* needle)
{
    return hay && needle && strcasestr(hay, needle) != NULL;
}

bool
pg_is_sensitive_path(const char* path)
{
    if (!path || !path[0]) {
        return false;
    }
    /* Path-level rules (credential directories) need the full path. */
    static const char* const k_path_sub[] = {
        "/.ssh/", "/.aws/", "/.kube/", "/secrets/", "/.config/gcloud",
        "/.gnupg/", "/.docker/", "/.git-credentials",
    };
    for (size_t i = 0; i < sizeof(k_path_sub) / sizeof(k_path_sub[0]); i++) {
        if (strstr(path, k_path_sub[i]) != NULL) {
            return true;
        }
    }
    const char* base = strrchr(path, '/');
    base = base ? base + 1 : path;
    return pg_is_sensitive_basename(base);
}

/* Path-independent basename predicate: the single source of truth shared by
 * pg_is_sensitive_path and the search/find post-filter (a search hit path may
 * be workspace-relative, so the basename rule must not depend on the path). */
bool
pg_is_sensitive_basename(const char* base)
{
    if (!base || !base[0]) {
        return false;
    }

    static const char* const k_exact[] = {
        ".env",        ".netrc",     "_netrc",    ".pgpass",
        ".git-credentials", "credentials", "id_rsa",   "id_dsa",
        "id_ecdsa",    "id_ed25519", "kubeconfig", ".htpasswd", "shadow",
    };
    if (pg_basename_is(base, k_exact, sizeof(k_exact) / sizeof(k_exact[0]))) {
        return true;
    }
    /* .env.<suffix> (e.g. .env.local, .env.production) */
    if ((strncmp(base, ".env.", 5) == 0) || strcmp(base, ".env") == 0) {
        return true;
    }
    static const char* const k_ext[] = {
        ".pem", ".key", ".p12", ".pfx", ".jks", ".keystore", ".secret",
    };
    for (size_t i = 0; i < sizeof(k_ext) / sizeof(k_ext[0]); i++) {
        if (pg_ends_with(base, k_ext[i])) {
            return true;
        }
    }
    static const char* const k_base_sub[] = {
        "secret", "credential", "password", "passwd", "private_key", "apikey", "api_key",
    };
    for (size_t i = 0; i < sizeof(k_base_sub) / sizeof(k_base_sub[0]); i++) {
        if (pg_contains_ci(base, k_base_sub[i])) {
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Path resolution helpers                                             */
/* ------------------------------------------------------------------ */

bool
pg_path_under(const char* canon_path, const char* canon_base)
{
    if (!canon_path || !canon_base || !canon_base[0]) {
        return false;
    }
    size_t bl = strlen(canon_base);
    if (strcmp(canon_path, canon_base) == 0) {
        return true;
    }
    return strncmp(canon_path, canon_base, bl) == 0 && canon_path[bl] == '/';
}

/* Lexically normalize an absolute path (resolve '.' and '..'). */
static void
pg_lex_normalize(const char* in, char* out, size_t out_sz)
{
    if (!out || out_sz == 0) {
        return;
    }
    size_t o = 0;
    out[0] = '\0';
    const char* p = in ? in : "";
    while (*p == '/') {
        p++;
    }
    while (*p) {
        const char* seg = p;
        while (*p && *p != '/') {
            p++;
        }
        size_t seglen = (size_t)(p - seg);
        while (*p == '/') {
            p++;
        }
        if (seglen == 1 && seg[0] == '.') {
            continue;
        }
        if (seglen == 2 && seg[0] == '.' && seg[1] == '.') {
            if (o > 0) {
                size_t k = o;
                while (k > 0 && out[k - 1] != '/') {
                    k--;
                }
                o = (k > 0) ? k - 1 : 0; /* drop "/comp", keep parent */
                out[o] = '\0';
            }
            continue;
        }
        size_t room = (o + 2 < out_sz) ? out_sz - o - 2 : 0;
        if (room == 0) {
            break; /* buffer full; bounded safety */
        }
        if (seglen > room) {
            seglen = room;
        }
        out[o++] = '/';
        memcpy(out + o, seg, seglen);
        o += seglen;
        out[o] = '\0';
    }
    if (o == 0) {
        out[0] = '/';
        out[1] = '\0';
    }
}

/* Canonicalize a path that may not exist: realpath the longest existing prefix
 * then append the remaining tail lexically. Returns false if nothing resolves. */
bool
pg_canonicalize(const char* path, char* out, size_t out_sz)
{
    if (!path || !path[0] || !out || out_sz == 0) {
        return false;
    }
    char buf[PATH_MAX];
    if (snprintf(buf, sizeof(buf), "%s", path) >= (int)sizeof(buf)) {
        return false;
    }
    if (realpath(buf, out)) {
        return true;
    }
    size_t len = strlen(buf);
    for (size_t i = len; i > 1; i--) {
        if (buf[i - 1] == '/') {
            buf[i - 1] = '\0';
            if (realpath(buf, out)) {
                size_t l = strlen(out);
                size_t rem = len - (i - 1);
                if (l + rem + 1 <= out_sz) {
                    memcpy(out + l, path + (i - 1), rem + 1);
                }
                return true;
            }
            buf[i - 1] = '/';
        }
    }
    return false;
}

static bool
pg_target_has_dotdot(const char* target)
{
    /* '..' as a full path component */
    const char* p = target;
    while ((p = strstr(p, "..")) != NULL) {
        char before = p > target ? p[-1] : '\0';
        char after = p[2];
        if ((before == '\0' || before == '/') && (after == '\0' || after == '/')) {
            return true;
        }
        p += 2;
    }
    return false;
}

/* Parent directory of a canonical path (lexical). */
static void
pg_parent_dir(const char* canon, char* out, size_t out_sz)
{
    snprintf(out, out_sz, "%s", canon ? canon : "");
    char* slash = strrchr(out, '/');
    if (slash) {
        if (slash == out) {
            out[1] = '\0';
        } else {
            *slash = '\0';
        }
    }
}

/* ------------------------------------------------------------------ */
/* Write gate for a single target path                                 */
/* ------------------------------------------------------------------ */

static bool
pg_gate_write_target(const char* ws_canon, const char* target, ai_path_gate_result_t* res)
{
    if (!target || !target[0]) {
        return false;
    }
    res->type = AI_PATH_GATE_NONE;
    res->force_confirmation = false;
    res->reason[0] = '\0';

    bool absolute = (target[0] == '/');
    char joined[PATH_MAX];
    if (absolute) {
        snprintf(joined, sizeof(joined), "%s", target);
    } else {
        if (snprintf(joined, sizeof(joined), "%s/%s", ws_canon, target) >= (int)sizeof(joined)) {
            res->type = AI_PATH_GATE_WRITE_ESCAPE;
            res->risk = AI_RISK_HIGH;
            res->force_confirmation = true;
            snprintf(res->reason, sizeof(res->reason),
                     "write path too long or escapes workspace: %.120s", target);
            return true;
        }
    }

    if (pg_is_sensitive_path(target) || pg_is_sensitive_path(joined)) {
        res->type = AI_PATH_GATE_WRITE_SENSITIVE;
        res->risk = AI_RISK_HIGH;
        res->force_confirmation = true;
        snprintf(res->reason, sizeof(res->reason),
                 "write to sensitive/secret path requires confirmation: %.150s", target);
        return true;
    }

    char canon[PATH_MAX];
    bool have_canon = pg_canonicalize(joined, canon, sizeof(canon));
    char ws_norm[PATH_MAX];
    pg_lex_normalize(ws_canon, ws_norm, sizeof(ws_norm));
    bool inside;
    if (have_canon) {
        inside = pg_path_under(canon, ws_canon);
    } else {
        char jn[PATH_MAX];
        pg_lex_normalize(joined, jn, sizeof(jn));
        inside = pg_path_under(jn, ws_norm);
    }

    if (!inside) {
        bool escape = pg_target_has_dotdot(target);
        char parent[PATH_MAX];
        if (have_canon) {
            pg_parent_dir(canon, parent, sizeof(parent));
        } else {
            pg_parent_dir(joined, parent, sizeof(parent));
        }
        if (!escape && parent[0] && ai_path_gate_dir_granted(ws_canon, parent)) {
            return false; /* covered by an "Always" grant for this directory */
        }
        res->type = escape ? AI_PATH_GATE_WRITE_ESCAPE : AI_PATH_GATE_WRITE_OUTSIDE;
        res->risk = AI_RISK_HIGH;
        res->force_confirmation = true;
        snprintf(res->reason, sizeof(res->reason),
                 escape ? "write path escapes the workspace via '..': %.150s"
                        : "write target is outside the workspace: %.150s",
                 target);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* apply_patch multi-target parsing                                    */
/* ------------------------------------------------------------------ */

static bool
pg_parse_patch_path(const char* line, const char* prefix, char* out, size_t out_sz)
{
    size_t pl = strlen(prefix);
    if (strncmp(line, prefix, pl) != 0) {
        return false;
    }
    const char* path = line + pl;
    while (*path == ' ') {
        path++;
    }
    snprintf(out, out_sz, "%s", path);
    return out[0] != '\0';
}

/* ------------------------------------------------------------------ */
/* Public assessment entry point                                       */
/* ------------------------------------------------------------------ */

ai_path_gate_result_t
ai_path_gate_assess(const char* workspace_root, const char* tool_name, const csilk_json_t* args)
{
    ai_path_gate_result_t res = {AI_PATH_GATE_NONE, AI_RISK_READ_ONLY, false, {0}};
    if (!workspace_root || !workspace_root[0] || !tool_name || !args) {
        return res;
    }
    char ws_canon[PATH_MAX];
    if (!realpath(workspace_root, ws_canon)) {
        snprintf(ws_canon, sizeof(ws_canon), "%s", workspace_root);
    }

    /* Sensitive read gate: any Safe-level content-retrieval tool can exfiltrate
     * a secret file to the model, so gate read_file/view_image plus the search
     * and listing tools whose path argument may name a sensitive file. */
    if (strcmp(tool_name, "read_file") == 0 || strcmp(tool_name, "view_image") == 0 ||
        strcmp(tool_name, "search_files") == 0 || strcmp(tool_name, "list_dir") == 0 ||
        strcmp(tool_name, "find_files") == 0 || strcmp(tool_name, "file_outline") == 0 ||
        strcmp(tool_name, "lsp_query") == 0) {
        const char* path = csilk_json_get_string(args, "path");
        if (path && path[0] && pg_is_sensitive_path(path)) {
            res.type = AI_PATH_GATE_SENSITIVE_READ;
            res.risk = AI_RISK_HIGH;
            res.force_confirmation = true;
            snprintf(res.reason, sizeof(res.reason),
                     "read of sensitive/secret file requires confirmation: %.150s", path);
            return res;
        }
        return res;
    }

    /* Write approval gate (apply_patch) */
    if (strcmp(tool_name, "apply_patch") == 0) {
        const char* path = csilk_json_get_string(args, "path");
        if (path && path[0]) {
            if (pg_gate_write_target(ws_canon, path, &res)) {
                return res;
            }
        }
        const char* patch = csilk_json_get_string(args, "patch");
        if (patch && patch[0]) {
            char        line[PATH_MAX];
            const char* pp = patch;
            while (*pp) {
                const char* nl = strchr(pp, '\n');
                size_t      ll = nl ? (size_t)(nl - pp) : strlen(pp);
                if (ll >= sizeof(line)) {
                    ll = sizeof(line) - 1;
                }
                memcpy(line, pp, ll);
                line[ll] = '\0';
                char target[PATH_MAX];
                if (pg_parse_patch_path(line, "*** Update File:", target, sizeof(target)) ||
                    pg_parse_patch_path(line, "*** Add File:", target, sizeof(target)) ||
                    pg_parse_patch_path(line, "*** Delete File:", target, sizeof(target))) {
                    if (pg_gate_write_target(ws_canon, target, &res)) {
                        return res;
                    }
                }
                if (!nl) {
                    break;
                }
                pp = nl + 1;
            }
        }
        return res;
    }

    /* Bash workspace gate */
    if (strcmp(tool_name, "shell_exec") == 0 || strcmp(tool_name, "shell_command") == 0 ||
        strcmp(tool_name, "exec_command") == 0) {
        const char* cmd = csilk_json_get_string(args, "command");
        if (!cmd || !cmd[0]) {
            cmd = csilk_json_get_string(args, "cmd");
        }
        if (cmd && pg_gate_bash(ws_canon, cmd, &res)) {
            return res;
        }
        return res;
    }

    return res;
}
