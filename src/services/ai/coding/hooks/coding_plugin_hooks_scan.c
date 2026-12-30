#include "services/ai/coding/hooks/coding_plugin_hooks_priv.h"

#include "csilk/csilk.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* Command expansion + JSON hook arrays                                       */
/* -------------------------------------------------------------------------- */

static void
expand_command_vars(const char* src, const char* pdir, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    size_t oi = 0;
    if (!src) {
        out[0] = '\0';
        return;
    }
    for (size_t i = 0; src[i] && oi + 1 < cap;) {
        const char* repl = NULL;
        size_t      skip = 0;
        if (strncmp(src + i, "${CLAUDE_PLUGIN_ROOT}", 21) == 0) {
            repl = pdir;
            skip = 21;
        } else if (strncmp(src + i, "$CLAUDE_PLUGIN_ROOT", 19) == 0) {
            repl = pdir;
            skip = 19;
        } else if (strncmp(src + i, "${PICO_PLUGIN_ROOT}", 19) == 0) {
            repl = pdir;
            skip = 19;
        } else if (strncmp(src + i, "$PICO_PLUGIN_ROOT", 17) == 0) {
            repl = pdir;
            skip = 17;
        }
        if (repl) {
            size_t rl = strlen(repl);
            size_t copy = rl;
            if (oi + copy >= cap) {
                copy = cap - oi - 1;
            }
            memcpy(out + oi, repl, copy);
            oi += copy;
            i += skip;
        } else {
            out[oi++] = src[i++];
        }
    }
    out[oi] = '\0';
}

static const char*
manifest_hooks_path(const csilk_json_t* manifest)
{
    if (!manifest || !csilk_json_is_object(manifest)) {
        return NULL;
    }
    const csilk_json_t* node = csilk_json_get(manifest, "hooks");
    if (node && csilk_json_is_string(node)) {
        const char* s = csilk_json_string_value(node);
        return (s && s[0]) ? s : NULL;
    }
    return NULL;
}

static void
parse_cc_event_object(const csilk_json_t* ev_obj,
                      const char*         pdir,
                      coding_plugin_hook_list_t* out)
{
    if (!ev_obj || !csilk_json_is_object(ev_obj)) {
        return;
    }
    size_t nk = csilk_json_object_size(ev_obj);
    for (size_t ki = 0; ki < nk; ki++) {
        const char* key = csilk_json_object_key(ev_obj, ki);
        const csilk_json_t* val = csilk_json_object_val(ev_obj, ki);
        char canon[64];
        if (!key || !coding_plugin_hook_event_canonical(key, canon, sizeof(canon))) {
            continue;
        }
        if (csilk_json_is_array(val)) {
            size_t n = csilk_json_array_size(val);
            for (size_t i = 0; i < n; i++) {
                const csilk_json_t* item = csilk_json_array_get(val, i);
                if (csilk_json_is_string(item)) {
                    coding_plugin_hook_t h;
                    memset(&h, 0, sizeof(h));
                    snprintf(h.event, sizeof(h.event), "%s", canon);
                    expand_command_vars(csilk_json_string_value(item), pdir, h.command, sizeof(h.command));
                    coding_plugin_hook_list_append_unique(out, &h);
                    continue;
                }
                if (!csilk_json_is_object(item)) {
                    continue;
                }
                const char* matcher = csilk_json_get_string(item, "matcher");
                const csilk_json_t* sub = csilk_json_get_array(item, "hooks");
                if (!sub || !csilk_json_is_array(sub)) {
                    continue;
                }
                size_t sn = csilk_json_array_size(sub);
                for (size_t si = 0; si < sn; si++) {
                    const csilk_json_t* sh = csilk_json_array_get(sub, si);
                    const char* cmd = NULL;
                    const char* type = NULL;
                    int timeout_ms = 0;
                    if (csilk_json_is_object(sh)) {
                        cmd = csilk_json_get_string(sh, "command");
                        const csilk_json_t* tn = csilk_json_get(sh, "type");
                        if (tn && csilk_json_is_string(tn)) {
                            type = csilk_json_string_value(tn);
                        }
                        const csilk_json_t* to = csilk_json_get(sh, "timeout");
                        if (to && csilk_json_is_number(to)) {
                            double secs = csilk_json_number_value(to);
                            if (secs > 0 && secs < 3600) {
                                timeout_ms = (int)(secs * 1000.0);
                            }
                        }
                    } else if (csilk_json_is_string(sh)) {
                        cmd = csilk_json_string_value(sh);
                    }
                    if (!cmd || !cmd[0]) {
                        continue;
                    }
                    if (type && type[0] && strcasecmp(type, "command") != 0) {
                        continue;
                    }
                    coding_plugin_hook_t h;
                    memset(&h, 0, sizeof(h));
                    snprintf(h.event, sizeof(h.event), "%s", canon);
                    snprintf(h.matcher, sizeof(h.matcher), "%s", matcher ? matcher : "");
                    expand_command_vars(cmd, pdir, h.command, sizeof(h.command));
                    h.timeout_ms = timeout_ms;
                    coding_plugin_hook_list_append_unique(out, &h);
                }
            }
        }
    }
}

static void
parse_hooks_document(const csilk_json_t* doc,
                     const char*         pdir,
                     coding_plugin_hook_list_t* out)
{
    if (!doc || !csilk_json_is_object(doc)) {
        return;
    }
    const csilk_json_t* inner = csilk_json_get_object(doc, "hooks");
    if (inner && csilk_json_is_object(inner)) {
        parse_cc_event_object(inner, pdir, out);
        return;
    }
    parse_cc_event_object(doc, pdir, out);
}

/* -------------------------------------------------------------------------- */
/* Plugin manifest + hooks discovery                                          */
/* -------------------------------------------------------------------------- */

int
coding_plugin_hook_mkdir_p(const char* path)
{
    if (!path || !path[0]) {
        return -1;
    }
    char tmp[1024];
    size_t n = strlen(path);
    if (n >= sizeof(tmp)) {
        return -1;
    }
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
                return -1;
            }
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    struct stat st;
    return (stat(tmp, &st) == 0 && S_ISDIR(st.st_mode)) ? 0 : -1;
}

bool
coding_plugin_hook_write_atomic(const char* path,
                                const char* data,
                                size_t      len,
                                char*       err_buf,
                                size_t      err_cap)
{
    (void)err_buf;
    (void)err_cap;
    if (!path || !data) {
        return false;
    }
    char tmp[1200];
    int  n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(tmp)) {
        return false;
    }
    FILE* fp = fopen(tmp, "wb");
    if (!fp) {
        return false;
    }
    bool ok = fwrite(data, 1, len, fp) == len;
    ok = (fflush(fp) == 0) && ok;
    ok = (fsync(fileno(fp)) == 0) && ok;
    (void)fchmod(fileno(fp), 0600);
    fclose(fp);
    if (!ok || rename(tmp, path) != 0) {
        (void)unlink(tmp);
        return false;
    }
    return true;
}

static char*
read_capped(const char* path, size_t max_bytes)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return NULL;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    char* buf = (char*)malloc(max_bytes + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = fread(buf, 1, max_bytes, fp);
    fclose(fp);
    buf[n] = '\0';
    return buf;
}

bool
coding_plugin_hook_manifest_meta(const char*  pdir,
                                 char*        plugin_id,
                                 size_t       id_cap,
                                 const char** out_marketplace,
                                 char*        marketplace_buf,
                                 size_t       marketplace_cap)
{
    (void)out_marketplace;
    if (marketplace_buf && marketplace_cap > 0) {
        snprintf(marketplace_buf, marketplace_cap, "local");
    }
    if (!pdir || !pdir[0] || !plugin_id || id_cap == 0) {
        return false;
    }
    char mpath[1024];
    if (snprintf(mpath, sizeof(mpath), "%s/plugin.json", pdir) >= (int)sizeof(mpath)) {
        return false;
    }
    char* raw = read_capped(mpath, 65536);
    csilk_json_t* man = raw ? csilk_json_parse(raw) : NULL;
    free(raw);
    const char* id = man ? csilk_json_get_string(man, "id") : NULL;
    const char* src_dir = strrchr(pdir, '/');
    if (!id || !id[0]) {
        id = src_dir ? src_dir + 1 : pdir;
    }
    snprintf(plugin_id, id_cap, "%s@local", id);
    const char* mkt = man ? csilk_json_get_string(man, "marketplace") : NULL;
    if (mkt && mkt[0] && marketplace_buf && marketplace_cap > 0) {
        snprintf(marketplace_buf, marketplace_cap, "%s", mkt);
        snprintf(plugin_id, id_cap, "%s@%s", id, mkt);
    }
    csilk_json_free(man);
    return true;
}

bool
coding_plugin_hook_scan_with_meta(const char*                pdir,
                                  const char*                plugin_id,
                                  coding_plugin_hook_list_t* out,
                                  char*                      plugin_name,
                                  size_t                     plugin_name_cap,
                                  char*                      marketplace,
                                  size_t                     marketplace_cap,
                                  char*                      err_buf,
                                  size_t                     err_cap)
{
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!pdir || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    char mpath[1024];
    if (snprintf(mpath, sizeof(mpath), "%s/plugin.json", pdir) >= (int)sizeof(mpath)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "plugin path too long");
        }
        return false;
    }
    char* raw_man = read_capped(mpath, 65536);
    csilk_json_t* man = raw_man ? csilk_json_parse(raw_man) : NULL;
    free(raw_man);
    const char* name = man ? csilk_json_get_string(man, "name") : NULL;
    const char* id = man ? csilk_json_get_string(man, "id") : NULL;
    const char* mkt = man ? csilk_json_get_string(man, "marketplace") : NULL;
    if (plugin_name && plugin_name_cap > 0) {
        snprintf(plugin_name, plugin_name_cap, "%s", (name && name[0]) ? name : (id ? id : ""));
    }
    if (marketplace && marketplace_cap > 0) {
        snprintf(marketplace, marketplace_cap, "%s", (mkt && mkt[0]) ? mkt : "local");
    }
    const char* hooks_path = manifest_hooks_path(man);
    if (man && hooks_path) {
        char hp[1024];
        if (snprintf(hp, sizeof(hp), "%s", hooks_path) < (int)sizeof(hp) && hooks_path[0]) {
            if (hooks_path[0] != '/') {
                snprintf(hp, sizeof(hp), "%s/%s", pdir, hooks_path);
            }
            struct stat st;
            if (stat(hp, &st) == 0) {
                char* raw_h = read_capped(hp, 131072);
                csilk_json_t* doc = raw_h ? csilk_json_parse(raw_h) : NULL;
                free(raw_h);
                if (!doc) {
                    csilk_json_free(man);
                    if (err_buf && err_cap > 0) {
                        snprintf(err_buf, err_cap, "invalid hooks json in %s", hooks_path);
                    }
                    return false;
                }
                parse_hooks_document(doc, pdir, out);
                csilk_json_free(doc);
                csilk_json_free(man);
                return true;
            }
        }
    }
    if (man) {
        const csilk_json_t* inline_hooks = csilk_json_get(man, "hooks");
        if (inline_hooks && csilk_json_is_object(inline_hooks)) {
            parse_hooks_document(man, pdir, out);
        }
    }
    const char* candidates[2] = {"hooks/hooks.json", "hooks.json"};
    for (size_t ci = 0; ci < 2; ci++) {
        char hp[1024];
        if (snprintf(hp, sizeof(hp), "%s/%s", pdir, candidates[ci]) >= (int)sizeof(hp)) {
            continue;
        }
        struct stat st;
        if (stat(hp, &st) != 0) {
            continue;
        }
        char* raw_h = read_capped(hp, 131072);
        csilk_json_t* doc = raw_h ? csilk_json_parse(raw_h) : NULL;
        free(raw_h);
        if (doc) {
            parse_hooks_document(doc, pdir, out);
            csilk_json_free(doc);
        }
    }
    csilk_json_free(man);
    (void)plugin_id;
    return true;
}

bool
coding_plugin_hook_scan_plugin(const char*                plugin_dir,
                               const char*                plugin_id,
                               coding_plugin_hook_list_t* out,
                               char*                      err_buf,
                               size_t                     err_cap)
{
    return coding_plugin_hook_scan_with_meta(plugin_dir,
                                             plugin_id,
                                             out,
                                             NULL,
                                             0,
                                             NULL,
                                             0,
                                             err_buf,
                                             err_cap);
}
