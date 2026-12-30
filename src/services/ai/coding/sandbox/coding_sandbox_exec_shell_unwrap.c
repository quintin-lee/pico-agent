#include "services/ai/coding/sandbox/coding_sandbox_exec_policy_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox_exec_shell_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* Shell-wrapper unwrapper extracted from coding_sandbox_exec_shell.c to keep
 * that translation unit within the 500-line budget (AGENTS.md §3). The local
 * token helpers below serve only the unwrap state machine; the public token
 * extractor and the env -S payload helper come from the shell unit. */

static void
skip_ws(const char** pp)
{
    while (**pp && isspace((unsigned char)**pp)) {
        (*pp)++;
    }
}

static bool
token_in_list(const char* tok, const char* const* list, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (strcmp(tok, list[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void
skip_wrapper_opts(const char**        pp,
                  const char* const*  arg_opts,
                  size_t              arg_opt_count,
                  bool                stop_on_assign)
{
    char        opt[256];
    const char* p = *pp;
    const char* save = p;
    while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
        if (strcmp(opt, "--") == 0) {
            save = p;
            break;
        }
        if (token_in_list(opt, arg_opts, arg_opt_count)) {
            char skip_arg[256];
            (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
            save = p;
            continue;
        }
        if (opt[0] == '-' || (stop_on_assign && strchr(opt, '=') != NULL)) {
            save = p;
            continue;
        }
        p = save;
        break;
    }
    skip_ws(&p);
    *pp = p;
}

bool
coding_exec_policy_unwrap_shell_wrapper(const char* seg, char* out, size_t cap, bool* out_was_shell_c)
{
    if (out_was_shell_c) {
        *out_was_shell_c = false;
    }
    if (!seg || !seg[0] || !out || cap == 0) {
        return false;
    }
    char cur[2048];
    snprintf(cur, sizeof(cur), "%s", seg);
    bool unwrapped_any = false;

    for (int depth = 0; depth < 3; depth++) {
        char norm[2048];
        coding_sandbox_exec_normalize_leading_binary(cur, norm, sizeof(norm));
        if (!norm[0]) {
            break;
        }
        const char* p = norm;
        char        tok[256];
        if (!coding_sandbox_exec_extract_next_shell_token(&p, tok, sizeof(tok))) {
            break;
        }
        if (strcmp(tok, "env") == 0) {
            /* `env -S <payload>` re-splits payload like a shell, and any
             * trailing env arguments are passed to the re-split command, so
             * the unwrapped command is payload + remainder; never treat the
             * payload as the command name. */
            const char* scan = p;
            char        sopt[256];
            bool        saw_s = false;
            bool        inline_payload = false;
            const char* payload_src = NULL;
            const char* payload_end = NULL;
            while (coding_sandbox_exec_extract_next_shell_token(&scan, sopt, sizeof(sopt))) {
                if (strcmp(sopt, "--") == 0) break;
                if (sopt[0] != '-') break;
                if (strcmp(sopt, "-S") == 0 || strcmp(sopt, "--split-string") == 0) {
                    saw_s = true; /* value is the next token */
                    break;
                }
                if (strncmp(sopt, "-S", 2) == 0 || strncmp(sopt, "--split-string", 14) == 0) {
                    const char* eq = strchr(sopt, '=');
                    if (eq) {
                        saw_s = true;
                        inline_payload = true;
                        payload_src = eq + 1;
                        payload_end = sopt + strlen(sopt);
                        break;
                    }
                }
                /* Other option tokens (-u FOO, -C dir, ...): keep scanning;
                 * the fallback path below handles value consumption. */
            }
            if (saw_s) {
                const char* after = scan;
                /* payload_tok must outlive the copy below: the inline `-S=...`
                 * form points payload_src into the (outer-scoped) `sopt`
                 * token, the separate-value form into this buffer. */
                char payload_tok[2048];
                payload_tok[0] = '\0';
                if (!inline_payload) {
                    if (!coding_sandbox_exec_extract_next_shell_token(
                            &after, payload_tok, sizeof(payload_tok)) ||
                        !payload_tok[0]) {
                        break;
                    }
                    payload_src = payload_tok;
                    payload_end = payload_tok + strlen(payload_tok);
                }
                char payload_buf[2048];
                size_t plen = (size_t)(payload_end - payload_src);
                if (plen >= sizeof(payload_buf)) plen = sizeof(payload_buf) - 1;
                memcpy(payload_buf, payload_src, plen);
                payload_buf[plen] = '\0';
                char payload_cmd[2048];
                if (th_env_s_payload_to_command(payload_buf, payload_cmd, sizeof(payload_cmd))) {
                    if (*after) {
                        /* Compose in two steps with explicit size budgets so
                         * no single format directive can overflow: first the
                         * payload (bounded by payload_cmd's 2048), then the
                         * remainder into the space that is left (capped at
                         * 1021 bytes, clamped to what actually remains). */
                        snprintf(cur, sizeof(cur), "%s", payload_cmd);
                        size_t used = strlen(cur);
                        size_t remain = (used + 1 < sizeof(cur)) ? sizeof(cur) - used - 1 : 0;
                        size_t cap = remain < 1021 ? remain : 1021;
                        if (cap > 0 && used + 1 < sizeof(cur)) {
                            cur[used] = ' ';
                            snprintf(cur + used + 1, remain + 1, "%.*s", (int)cap, after);
                        }
                    } else {
                        snprintf(cur, sizeof(cur), "%s", payload_cmd);
                    }
                    unwrapped_any = true;
                    continue;
                }
                break;
            }
            static const char* const k_env_args[] = {"-u", "-C"};
            skip_wrapper_opts(&p, k_env_args, 2, true);
            if (*p) {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            break;
        }
        if (strcmp(tok, "nohup") == 0 || strcmp(tok, "command") == 0 ||
            strcmp(tok, "exec") == 0 || strcmp(tok, "time") == 0 ||
            strcmp(tok, "setsid") == 0 || strcmp(tok, "stdbuf") == 0 ||
            strcmp(tok, "eval") == 0 || strcmp(tok, "sudo") == 0) {
            if (strcmp(tok, "sudo") == 0) {
                static const char* const k_sudo_args[] = {"-u", "-g", "-C", "-h"};
                skip_wrapper_opts(&p, k_sudo_args, 4, false);
            } else if (strcmp(tok, "stdbuf") == 0) {
                static const char* const k_stdbuf_args[] = {"-i", "-o", "-e"};
                skip_wrapper_opts(&p, k_stdbuf_args, 3, false);
            } else {
                skip_ws(&p);
            }
            if (strcmp(tok, "eval") == 0 && *p) {
                char inner_eval[2048];
                if (coding_sandbox_exec_extract_next_shell_token(&p, inner_eval, sizeof(inner_eval)) &&
                    inner_eval[0]) {
                    snprintf(cur, sizeof(cur), "%s", inner_eval);
                    unwrapped_any = true;
                    if (out_was_shell_c) {
                        *out_was_shell_c = true;
                    }
                    continue;
                }
            }
            if (*p && *p != '-') {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            if (strcmp(tok, "command") == 0 && p[0] == '-' && (p[1] == 'v' || p[1] == 'V')) {
                break;
            }
            break;
        }
        if (strcmp(tok, "nice") == 0) {
            static const char* const k_nice_args[] = {"-n", "--adjustment"};
            skip_wrapper_opts(&p, k_nice_args, 2, false);
            if (*p) {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            break;
        }
        if (strcmp(tok, "timeout") == 0) {
            static const char* const k_to_args[] = {"-s", "-k", "--signal", "--kill-after"};
            char        opt[128];
            bool        skipped_duration = false;
            const char* save = p;
            while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "--") == 0) { save = p; continue; }
                if (token_in_list(opt, k_to_args, 4)) {
                    char skip_arg[128];
                    (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                    save = p;
                    continue;
                }
                if (!skipped_duration && opt[0] == '-') { save = p; continue; }
                if (!skipped_duration) { skipped_duration = true; save = p; continue; }
                p = save;
                break;
            }
            skip_ws(&p);
            if (skipped_duration && *p) {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            break;
        }
        static const char* const k_shells[] = {"sh", "bash", "zsh", "dash", "ash"};
        if (token_in_list(tok, k_shells, 5)) {
            char opt[128];
            bool saw_c = false;
            while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "--") == 0 || opt[0] != '-') break;
                if (opt[1] == '-') {
                    static const char* const k_sh_long[] = {"--login", "--noprofile", "--norc"};
                    if (token_in_list(opt, k_sh_long, 3)) continue;
                    /* Options that take a separate argument value (e.g.
                     * --rcfile /dev/null, --init-file <(cmd)): consume the
                     * value so it is never mistaken for the -c script. An
                     * unrecognized long option aborts unwrapping (fail
                     * closed) instead of guessing. */
                    static const char* const k_sh_long_arg[] = {
                        "--rcfile", "--init-file",
                    };
                    if (token_in_list(opt, k_sh_long_arg, 2)) {
                        char skip_val[256];
                        (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_val, sizeof(skip_val));
                        continue;
                    }
                    if (strchr(opt + 2, '=') != NULL) continue; /* long option with inline value */
                    break;
                }
                if (strchr(opt + 1, 'c') != NULL) { saw_c = true; break; }
                /* Other short options may carry an attached or separate
                 * value: `-o pipefail`, `-O shopt_override=on`, `-a name=val`,
                 * `-c cmd` (the -c check above only fires when 'c' is in the
                 * cluster). Consume a separate value token when present so it
                 * is never mistaken for the -c script; fail closed when the
                 * option itself is not understood. */
                {
                    const char* o = opt + 1;
                    while (*o) {
                        char oc = *o++;
                        if (oc == 'o' || oc == 'O' || oc == 'a') {
                            if (*o == '\0') {
                                char skip_val[256];
                                (void)coding_sandbox_exec_extract_next_shell_token(
                                    &p, skip_val, sizeof(skip_val));
                            }
                            break;
                        }
                        if (oc == 'c') { saw_c = true; break; }
                        /* Unrecognized short option in the cluster: stop
                         * unwrapping (fail closed). */
                        o = opt + strlen(opt);
                        break;
                    }
                    if (saw_c) break;
                }
            }
            if (saw_c) {
                const char* save_c = p;
                char        maybe_dd[16];
                if (coding_sandbox_exec_extract_next_shell_token(&p, maybe_dd, sizeof(maybe_dd)) &&
                    strcmp(maybe_dd, "--") != 0) {
                    p = save_c;
                }
                char inner[2048];
                if (coding_sandbox_exec_extract_next_shell_token(&p, inner, sizeof(inner)) &&
                    inner[0]) {
                    snprintf(cur, sizeof(cur), "%s", inner);
                    unwrapped_any = true;
                    if (out_was_shell_c) {
                        *out_was_shell_c = true;
                    }
                    continue;
                }
            }
            break;
        }
        break;
    }

    if (unwrapped_any) {
        snprintf(out, cap, "%s", cur);
    } else {
        out[0] = '\0';
    }
    return unwrapped_any;
}

