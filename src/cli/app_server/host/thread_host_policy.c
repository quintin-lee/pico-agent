#include "cli/app_server/host/thread_host_priv.h"

#include "cli/config/coding_config.h"
#include "cli/config/coding_config_priv.h"
#include "cli/config/coding_config_runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool
th_parse_sandbox_strict(const char* s, ai_sandbox_mode_t* out)
{
    if (!s || !out) {
        return false;
    }
    if (strcmp(s, "read-only") == 0) {
        *out = AI_SANDBOX_READ_ONLY;
        return true;
    }
    if (strcmp(s, "workspace-write") == 0) {
        *out = AI_SANDBOX_WORKSPACE_WRITE;
        return true;
    }
    if (strcmp(s, "danger-full-access") == 0) {
        *out = AI_SANDBOX_DANGER_FULL_ACCESS;
        return true;
    }
    return false;
}

bool
th_parse_approval_strict(const char* s, ai_approval_policy_t* out)
{
    if (!s || !out) {
        return false;
    }
    if (strcmp(s, "untrusted") == 0) {
        *out = AI_APPROVAL_UNTRUSTED;
        return true;
    }
    if (strcmp(s, "on-request") == 0) {
        *out = AI_APPROVAL_ON_REQUEST;
        return true;
    }
    if (strcmp(s, "on-failure") == 0) {
        *out = AI_APPROVAL_ON_FAILURE;
        return true;
    }
    if (strcmp(s, "never") == 0) {
        *out = AI_APPROVAL_NEVER;
        return true;
    }
    return false;
}

static bool
is_untrusted_workspace(const pico_coding_config_t* cfg)
{
    if (!cfg) {
        return true;
    }
    if (strcmp(cfg->workspace_trust_level, "trusted") == 0) {
        return false;
    }
    if (strcmp(cfg->workspace_trust_level, "untrusted") == 0) {
        return true;
    }
    const char* strict = getenv("PICO_AGENT_STRICT_TRUST");
    return !(strict && strcmp(strict, "0") == 0);
}

bool
th_resolve_effective_policy(thread_host_t*        h,
                            const char*           project_path,
                            bool                  has_cat_sb,
                            ai_sandbox_mode_t     cat_sb,
                            bool                  has_cat_ap,
                            ai_approval_policy_t  cat_ap,
                            ai_sandbox_mode_t*    out_sb,
                            ai_approval_policy_t* out_ap,
                            bool*                 out_cat_clamped,
                            char*                 warn_buf,
                            size_t                warn_cap)
{
    if (out_cat_clamped) {
        *out_cat_clamped = false;
    }
    if (warn_buf && warn_cap > 0) {
        warn_buf[0] = '\0';
    }
    ai_sandbox_mode_t    ceil_sb = h->opts.has_sandbox ? h->opts.default_sandbox : AI_SANDBOX_WORKSPACE_WRITE;
    ai_approval_policy_t ceil_ap = h->opts.has_approval ? h->opts.default_approval : AI_APPROVAL_ON_REQUEST;

    pico_coding_config_load_opts_t lopts = {
        .strict = h->opts.strict_config,
        .ignore_user_config = h->opts.ignore_user_config,
        .ignore_rules = h->opts.ignore_rules,
    };
    pico_coding_config_t* pcfg = (pico_coding_config_t*)calloc(1, sizeof(*pcfg));
    if (pcfg && project_path && project_path[0]) {
        char err[256] = {0};
        if (pico_coding_config_load_ex(project_path, h->opts.profile, &lopts, pcfg, err, sizeof(err)) == 0) {
            if (pcfg->has_sandbox && pcfg->sandbox < ceil_sb) {
                ceil_sb = pcfg->sandbox;
            }
            if (pcfg->has_approval && pcfg->approval < ceil_ap) {
                ceil_ap = pcfg->approval;
            }
            if (is_untrusted_workspace(pcfg)) {
                if (ceil_sb > AI_SANDBOX_WORKSPACE_WRITE) {
                    ceil_sb = AI_SANDBOX_WORKSPACE_WRITE;
                }
                if (ceil_ap > AI_APPROVAL_ON_REQUEST) {
                    ceil_ap = AI_APPROVAL_ON_REQUEST;
                }
            }
        }
    }
    free(pcfg);

    ai_sandbox_mode_t    eff_sb = ceil_sb;
    ai_approval_policy_t eff_ap = ceil_ap;
    bool                 clamped = false;

    if (has_cat_sb) {
        if (cat_sb > ceil_sb) {
            clamped = true;
            if (warn_buf && warn_cap > 0) {
                snprintf(warn_buf, warn_cap,
                         "sandboxMode '%s' clamped to '%s' for project policy",
                         ai_sandbox_mode_to_string(cat_sb),
                         ai_sandbox_mode_to_string(ceil_sb));
            }
        } else {
            eff_sb = cat_sb;
        }
    }
    if (has_cat_ap) {
        if (cat_ap > ceil_ap) {
            clamped = true;
            if (warn_buf && warn_cap > 0 && !warn_buf[0]) {
                snprintf(warn_buf, warn_cap,
                         "approvalPolicy '%s' clamped to '%s' for project policy",
                         ai_approval_policy_to_string(cat_ap),
                         ai_approval_policy_to_string(ceil_ap));
            }
        } else {
            eff_ap = cat_ap;
        }
    }

    pico_config_requirements_t* reqs = (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
    if (reqs) {
        char rerr[256] = {0};
        if (pico_coding_requirements_load(reqs, false, rerr, sizeof(rerr)) == 0 && reqs->loaded) {
            bool sb_cl = false;
            bool ap_cl = false;
            eff_sb = pico_coding_requirements_clamp_sandbox(reqs, eff_sb, &sb_cl);
            eff_ap = pico_coding_requirements_clamp_approval(reqs, eff_ap, &ap_cl);
            if (sb_cl || ap_cl) {
                clamped = true;
                if (warn_buf && warn_cap > 0 && !warn_buf[0]) {
                    snprintf(warn_buf, warn_cap,
                             "policy clamped by requirements (%s)",
                             reqs->source_path[0] ? reqs->source_path : "requirements.toml");
                }
            }
        }
        free(reqs);
    }

    if (out_sb) {
        *out_sb = eff_sb;
    }
    if (out_ap) {
        *out_ap = eff_ap;
    }
    if (out_cat_clamped) {
        *out_cat_clamped = clamped;
    }
    return true;
}

bool
th_check_session_file_safe(const char* sessions_dir,
                           const char* filename,
                           char*       out_full,
                           size_t      full_cap,
                           char*       err_buf,
                           size_t      err_cap)
{
    if (!sessions_dir || !filename || !filename[0]) {
        return false;
    }
    char full[PATH_MAX];
    if (snprintf(full, sizeof(full), "%s/%s", sessions_dir, filename) >= (int)sizeof(full)) {
        return false;
    }
    struct stat lst;
    if (lstat(full, &lst) != 0) {
        return false;
    }
    if (S_ISLNK(lst.st_mode)) {
        char dir_real[PATH_MAX];
        char file_real[PATH_MAX];
        if (!realpath(sessions_dir, dir_real) || !realpath(full, file_real)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "skipped broken session symlink: %s", filename);
            }
            return false;
        }
        size_t dlen = strlen(dir_real);
        if (strncmp(file_real, dir_real, dlen) != 0 ||
            (file_real[dlen] != '/' && file_real[dlen] != '\0')) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "rejected escaping session symlink: %s", filename);
            }
            return false;
        }
    }
    if (out_full && full_cap > 0) {
        snprintf(out_full, full_cap, "%s", full);
    }
    return true;
}

int
th_write_json_atomic(const char* path, const csilk_json_t* doc)
{
    if (!path || !doc) {
        return -1;
    }
    static _Atomic unsigned s_seq = 0;
    unsigned seq = atomic_fetch_add(&s_seq, 1) + 1;
    char tmp[PATH_MAX + 64];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld.%u", path, (long)getpid(), seq) >= (int)sizeof(tmp)) {
        return -1;
    }
    size_t slen = 0;
    char*  data = csilk_json_serialize(doc, &slen);
    if (!data) {
        return -1;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        free(data);
        return -1;
    }
    size_t off = 0;
    int    rc = 0;
    while (off < slen) {
        ssize_t w = write(fd, data + off, slen - off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            rc = -1;
            break;
        }
        off += (size_t)w;
    }
    free(data);
    if (close(fd) != 0) {
        rc = -1;
    }
    if (rc != 0 || rename(tmp, path) != 0) {
        (void)unlink(tmp);
        return -1;
    }
    return 0;
}
