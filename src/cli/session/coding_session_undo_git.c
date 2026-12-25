#include "cli/session/coding_session_undo_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int
git_exec_capture(const char* ws,
                 const char* tmp_index,
                 char* const argv[],
                 char*       out_buf,
                 size_t      out_cap)
{
    if (out_buf && out_cap > 0) {
        out_buf[0] = '\0';
    }
    int pfd[2] = {-1, -1};
    if (out_buf && out_cap > 0 && pipe(pfd) != 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (pfd[0] >= 0) {
            close(pfd[0]);
            close(pfd[1]);
        }
        return -1;
    }
    if (pid == 0) {
        if (pfd[0] >= 0) {
            close(pfd[0]);
            dup2(pfd[1], STDOUT_FILENO);
            close(pfd[1]);
        } else {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) {
                dup2(dn, STDOUT_FILENO);
                if (dn > STDERR_FILENO) {
                    close(dn);
                }
            }
        }
        int dn_err = open("/dev/null", O_WRONLY);
        if (dn_err >= 0) {
            dup2(dn_err, STDERR_FILENO);
            if (dn_err > STDERR_FILENO) {
                close(dn_err);
            }
        }
        setenv("GIT_TERMINAL_PROMPT", "0", 1);
        if (tmp_index && tmp_index[0]) {
            setenv("GIT_INDEX_FILE", tmp_index, 1);
        }
        if (ws && ws[0] && chdir(ws) != 0) {
            _exit(126);
        }
        execvp("git", argv);
        _exit(127);
    }
    if (pfd[1] >= 0) {
        close(pfd[1]);
    }
    size_t pos = 0;
    if (pfd[0] >= 0 && out_buf && out_cap > 1) {
        while (pos + 1 < out_cap) {
            ssize_t n = read(pfd[0], out_buf + pos, out_cap - 1 - pos);
            if (n > 0) {
                pos += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        out_buf[pos] = '\0';
        close(pfd[0]);
    }
    int status = 0;
    pid_t wrc;
    do {
        wrc = waitpid(pid, &status, 0);
    } while (wrc < 0 && errno == EINTR);
    if (wrc != pid) {
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

bool
coding_session_undo_priv_git_is_valid_sha40(const char* s)
{
    if (!s || strlen(s) != 40) {
        return false;
    }
    for (int i = 0; i < 40; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return true;
}

bool
coding_session_undo_priv_git_capture_ghost_tree(
    const char* workspace_root, char* out_sha, size_t sha_cap)
{
    if (out_sha && sha_cap > 0) {
        out_sha[0] = '\0';
    }
    if (!workspace_root || !workspace_root[0] || !out_sha || sha_cap < 41) {
        return false;
    }
    char        check[64] = {0};
    char* const chk_argv[] = {(char*)"git", (char*)"rev-parse", (char*)"--is-inside-work-tree", NULL};
    if (git_exec_capture(workspace_root, NULL, chk_argv, check, sizeof(check)) != 0 ||
        strncmp(check, "true", 4) != 0) {
        return false;
    }

    char tmp_dir[] = "/tmp/pico-ghost-idx-XXXXXX";
    if (!mkdtemp(tmp_dir)) {
        return false;
    }
    char tmp_idx[PATH_MAX];
    snprintf(tmp_idx, sizeof(tmp_idx), "%s/index", tmp_dir);

    char* const rt_argv[] = {(char*)"git", (char*)"read-tree", (char*)"HEAD", NULL};
    (void)git_exec_capture(workspace_root, tmp_idx, rt_argv, NULL, 0);

    char* const add_argv[] = {(char*)"git", (char*)"add", (char*)"-A", (char*)"--", (char*)".", NULL};
    if (git_exec_capture(workspace_root, tmp_idx, add_argv, NULL, 0) != 0) {
        unlink(tmp_idx);
        rmdir(tmp_dir);
        return false;
    }

    char        sha_buf[128] = {0};
    char* const wt_argv[] = {(char*)"git", (char*)"write-tree", NULL};
    int         wrc = git_exec_capture(workspace_root, tmp_idx, wt_argv, sha_buf, sizeof(sha_buf));
    unlink(tmp_idx);
    rmdir(tmp_dir);
    if (wrc != 0) {
        return false;
    }
    size_t sl = strlen(sha_buf);
    while (sl > 0 && (sha_buf[sl - 1] == '\n' || sha_buf[sl - 1] == '\r' || sha_buf[sl - 1] == ' ')) {
        sha_buf[--sl] = '\0';
    }
    if (!coding_session_undo_priv_git_is_valid_sha40(sha_buf)) {
        return false;
    }
    snprintf(out_sha, sha_cap, "%s", sha_buf);
    return true;
}

int
coding_session_undo_priv_git_restore_ghost_tree(const char* workspace_root,
                                                const char* ghost_tree,
                                                char*       summary_buf,
                                                size_t      summary_cap)
{
    if (!workspace_root || !workspace_root[0] ||
        !coding_session_undo_priv_git_is_valid_sha40(ghost_tree)) {
        return 0;
    }
    char cur_tree[64] = {0};
    bool have_cur = coding_session_undo_priv_git_capture_ghost_tree(
        workspace_root, cur_tree, sizeof(cur_tree));
    if (have_cur && strcmp(cur_tree, ghost_tree) == 0) {
        return 0;
    }

    /* 1. Compute files added after ghost_tree so we can delete them */
    char* added_list = NULL;
    if (have_cur) {
        added_list = (char*)calloc(65536, 1);
        if (added_list) {
            char* const diff_argv[] = {
                (char*)"git",
                (char*)"-c",
                (char*)"core.quotepath=false",
                (char*)"diff-tree",
                (char*)"-r",
                (char*)"--name-only",
                (char*)"--diff-filter=A",
                (char*)ghost_tree,
                (char*)cur_tree,
                NULL,
            };
            (void)git_exec_capture(workspace_root, NULL, diff_argv, added_list, 65536);
        }
    }

    /* 2. Compute files modified/deleted relative to ghost_tree for summary */
    char* changed_list = (char*)calloc(32768, 1);
    if (have_cur && changed_list) {
        char* const ch_argv[] = {
            (char*)"git",
            (char*)"-c",
            (char*)"core.quotepath=false",
            (char*)"diff-tree",
            (char*)"-r",
            (char*)"--name-only",
            (char*)ghost_tree,
            (char*)cur_tree,
            NULL,
        };
        (void)git_exec_capture(workspace_root, NULL, ch_argv, changed_list, 32768);
    }

    /* 3. Restore all files from ghost_tree using an isolated temp GIT_INDEX_FILE */
    char tmp_dir[] = "/tmp/pico-ghost-rst-XXXXXX";
    if (!mkdtemp(tmp_dir)) {
        free(added_list);
        free(changed_list);
        return -1;
    }
    char tmp_idx[PATH_MAX];
    snprintf(tmp_idx, sizeof(tmp_idx), "%s/index", tmp_dir);

    char* const rt_argv[] = {(char*)"git", (char*)"read-tree", (char*)ghost_tree, NULL};
    int         rrc = git_exec_capture(workspace_root, tmp_idx, rt_argv, NULL, 0);
    if (rrc == 0) {
        char* const co_argv[] = {
            (char*)"git", (char*)"checkout-index", (char*)"-a", (char*)"-f", NULL};
        rrc = git_exec_capture(workspace_root, tmp_idx, co_argv, NULL, 0);
    }
    unlink(tmp_idx);
    rmdir(tmp_dir);

    int restored = 0;
    if (rrc == 0 && added_list && added_list[0]) {
        char* save = NULL;
        for (char* ln = strtok_r(added_list, "\r\n", &save); ln; ln = strtok_r(NULL, "\r\n", &save)) {
            if (!ln[0] || strstr(ln, "..") != NULL || ln[0] == '/') {
                continue;
            }
            char full[PATH_MAX];
            if (snprintf(full, sizeof(full), "%s/%s", workspace_root, ln) < (int)sizeof(full)) {
                if (unlink(full) == 0 || errno == ENOENT) {
                    restored++;
                }
            }
        }
    }

    pico_cs_buf_t sb = {0};
    if (rrc == 0 && changed_list && changed_list[0]) {
        char* save = NULL;
        for (char* ln = strtok_r(changed_list, "\r\n", &save); ln; ln = strtok_r(NULL, "\r\n", &save)) {
            if (!ln[0]) {
                continue;
            }
            if (sb.len > 0) {
                pico_cs_buf_append(&sb, ", ");
            }
            pico_cs_buf_append(&sb, ln);
            restored++;
        }
    } else if (rrc == 0 && restored == 0) {
        restored = 1;
        pico_cs_buf_append(&sb, "workspace snapshot");
    }

    free(added_list);
    free(changed_list);
    if (summary_buf && summary_cap > 0) {
        snprintf(summary_buf, summary_cap, "%s", sb.data ? sb.data : "");
    }
    free(sb.data);
    return (rrc == 0) ? restored : -1;
}
