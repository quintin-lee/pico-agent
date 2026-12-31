/**
 * @file main.c
 * @brief pico-agent entry point: parse args -> initialize service -> run event loop -> graceful shutdown
 *
 * Usage:
 *   pico-agent [--port N] [--workers N] [--loopback-only]
 *   Environment: PORT (default 8080), PICO_AGENT_WORKERS (default 4),
 *               JWT_SECRET (required), PICO_AGENT_READ_TIMEOUT_MS (default 0/disabled)
 */

#include "cli/app_server/app_server.h"
#include "cli/exec/coding_cli.h"
#include "cli/mcp/mcp_server.h"
#include "cli/runner/runner_client.h"
#include "infrastructure/config/secret.h"
#include "interfaces/http/server_bootstrap.h"

#include "csilk/csilk.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Signal handler retains only async-signal-safe state: self-pipe write end + fallback flag */
static volatile sig_atomic_t g_sig_write_fd = -1;
static volatile sig_atomic_t g_shutdown_requested = 0;

typedef struct {
    pico_server_t* srv;
    int            read_fd;
    atomic_bool    stop;
} shutdown_watcher_ctx_t;

static void
handle_shutdown_signal(int sig)
{
    int           saved_errno = errno;
    unsigned char b = (unsigned char)sig;
    g_shutdown_requested = 1;
    int fd = (int)g_sig_write_fd;
    if (fd >= 0) {
        ssize_t n;
        do {
            n = write(fd, &b, 1);
        } while (n < 0 && errno == EINTR);
        (void)n;
    }
    errno = saved_errno;
}

static int
create_sig_pipe(int pipe_fds[2])
{
    if (pipe(pipe_fds) != 0) {
        pipe_fds[0] = -1;
        pipe_fds[1] = -1;
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        int flags = fcntl(pipe_fds[i], F_GETFL, 0);
        if (flags == -1 || fcntl(pipe_fds[i], F_SETFL, flags | O_NONBLOCK) == -1) {
            close(pipe_fds[0]);
            close(pipe_fds[1]);
            pipe_fds[0] = -1;
            pipe_fds[1] = -1;
            return -1;
        }
        int fd_flags = fcntl(pipe_fds[i], F_GETFD, 0);
        if (fd_flags != -1) {
            (void)fcntl(pipe_fds[i], F_SETFD, fd_flags | FD_CLOEXEC);
        }
    }
    return 0;
}

static void*
shutdown_watcher_thread(void* arg)
{
    shutdown_watcher_ctx_t* ctx = (shutdown_watcher_ctx_t*)arg;
    while (!atomic_load(&ctx->stop)) {
        if (g_shutdown_requested && ctx->srv) {
            pico_server_stop(ctx->srv);
            break;
        }
        struct pollfd pfd = {.fd = ctx->read_fd, .events = POLLIN, .revents = 0};
        int           rc = poll(&pfd, 1, 200);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (rc > 0 && (pfd.revents & POLLIN)) {
            char    buf[64];
            ssize_t r;
            bool    got_byte = false;
            while ((r = read(ctx->read_fd, buf, sizeof(buf))) > 0) {
                got_byte = true;
            }
            if (atomic_load(&ctx->stop)) {
                break;
            }
            if ((got_byte || g_shutdown_requested) && ctx->srv) {
                pico_server_stop(ctx->srv);
                break;
            }
        }
        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            break;
        }
    }
    return NULL;
}

static int
parse_port(const char* raw, int default_port)
{
    if (!raw || !raw[0]) {
        return default_port;
    }
    char* end = NULL;
    long  v = strtol(raw, &end, 10);
    if (end == raw || *end != '\0' || v < 1 || v > 65535) {
        return -1;
    }
    return (int)v;
}

int
main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);

    int arg_start = 1;
    if (argc >= 2) {
        if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0) {
            printf("pico-agent 0.2.0\n");
            return 0;
        }
        if (strcmp(argv[1], "exec") == 0) {
            return pico_cli_run_exec(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "cli") == 0) {
            return pico_cli_run_interactive(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "resume") == 0) {
            return pico_cli_run_resume(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "fork") == 0) {
            return pico_cli_run_fork(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "sessions") == 0) {
            return pico_cli_run_sessions(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "review") == 0) {
            return pico_cli_run_review(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "mcp") == 0) {
            return pico_cli_run_mcp(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "sandbox") == 0) {
            return pico_cli_run_sandbox(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "config") == 0) {
            return pico_cli_run_config(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "completion") == 0) {
            return pico_cli_run_completion(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "apply") == 0) {
            return pico_cli_run_apply(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "mcp-server") == 0) {
            return pico_mcp_server_run(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "execpolicy") == 0) {
            return pico_cli_run_execpolicy(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "plugin") == 0) {
            return pico_cli_run_plugin(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "login") == 0) {
            return pico_cli_run_login(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "logout") == 0) {
            return pico_cli_run_logout(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "auth") == 0) {
            return pico_cli_run_auth(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "features") == 0) {
            return pico_cli_run_features(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "doctor") == 0) {
            return pico_cli_run_doctor(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "agents") == 0) {
            return pico_cli_run_agents(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "worktree") == 0) {
            return pico_cli_run_worktree(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "memories") == 0) {
            return pico_cli_run_memories(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "app-server") == 0) {
            return pico_app_server_run(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "runner") == 0) {
            return pico_runner_run(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "serve") == 0) {
            arg_start = 2;
        }
    }

    int         port = 8080;
    int         workers = 0;
    bool        loopback_only = false;
    const char* port_env = config_env_get("PORT", NULL, 0, NULL);
    port = parse_port(port_env, port);
    if (port < 0) {
        fprintf(stderr, "FATAL: invalid PORT value '%s' (expected integer 1-65535)\n",
                port_env ? port_env : "");
        return 1;
    }

    for (int i = arg_start; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = parse_port(argv[++i], 8080);
            if (port < 0) {
                fprintf(stderr, "FATAL: invalid --port value\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--workers") == 0 && i + 1 < argc) {
            workers = atoi(argv[++i]);
            if (workers < 1 || workers > 16) {
                fprintf(stderr, "FATAL: --workers must be between 1 and 16\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--loopback-only") == 0) {
            loopback_only = true;
        } else if (strcmp(argv[i], "--help") == 0) {
            printf("Usage:\n"
                   "  pico-agent [serve] [--port N] [--workers N] [--loopback-only]\n"
                   "  pico-agent exec [resume --last|<id>] [options] <prompt>\n"
                   "  pico-agent cli [options] [initial prompt]\n"
                   "  pico-agent resume [--last|<id>] [options]\n"
                   "  pico-agent fork [--last|<id>] [options]\n"
                   "  pico-agent sessions [list|show|rename|delete|export] [options]\n"
                   "  pico-agent review [--base <ref>|--uncommitted|--commit <sha>] [options]\n"
                   "  pico-agent mcp [list|add|get|enable|disable|remove|test|tools|resources|read-resource|login|logout] [options]\n"
                   "  pico-agent sandbox [-C <dir>] [-s <mode>] [--allow-network] [--] <command...>\n"
                   "  pico-agent config [show|get|set|unset|trust|untrust|rules|profiles] [options]\n"
                   "  pico-agent completion <bash|zsh|fish>\n"
                   "  pico-agent apply [-C <dir>] [--check] [--stat] [--path <file>] [<patch-file>|-]\n"
                   "  pico-agent worktree [list|create|diff|apply|merge|remove|clean] [options]\n"
                   "  pico-agent memories [list|add|forget|clear] [options]\n"
                   "  pico-agent mcp-server [options]\n"
                   "  pico-agent execpolicy check [-C <dir>] [-s <mode>] [-a <policy>] [--ignore-rules] [--json] -- <cmd...>\n"
                   "  pico-agent login [--with-api-key] [--provider <id>] [--base-url <url>] [--model <m>]\n"
                   "  pico-agent logout [--provider <id>]\n"
                   "  pico-agent auth status [--json]\n"
                   "  pico-agent features [list|enable|disable] [options]\n"
                   "  pico-agent doctor [-C <dir>] [-p <profile>] [--config <path>] [--json]\n"
                   "  pico-agent agents [list|show <name>|create <name>] [-C <dir>] [--workspace] [--json]\n"
                   "  pico-agent app-server [generate-json-schema|generate-ts] [--listen stdio://|unix://PATH] [options]\n"
                   "  pico-agent runner --server <url> [options]\n"
                   "  pico-agent --version\n");
            return 0;
        }
    }

    pico_server_options_t opts = {
        .port = port,
        .workers = workers,
        .loopback_only = loopback_only,
    };
    pico_server_t* srv = NULL;
    char           err_buf[512] = {0};
    if (pico_server_create(&opts, &srv, err_buf, sizeof(err_buf)) != 0 || !srv) {
        fprintf(stderr, "FATAL: %s\n", err_buf[0] ? err_buf : "server initialization failed");
        return 1;
    }

    g_shutdown_requested = 0;
    g_sig_write_fd = -1;
    int                    sig_pipe[2] = {-1, -1};
    shutdown_watcher_ctx_t watcher_ctx = {.srv = srv, .read_fd = -1, .stop = false};
    pthread_t              watcher_thread;
    bool                   watcher_started = false;
    if (create_sig_pipe(sig_pipe) == 0) {
        watcher_ctx.read_fd = sig_pipe[0];
        g_sig_write_fd = sig_pipe[1];
        if (pthread_create(&watcher_thread, NULL, shutdown_watcher_thread, &watcher_ctx) == 0) {
            watcher_started = true;
        } else {
            CSILK_LOG_W("Failed to start shutdown watcher thread");
            g_sig_write_fd = -1;
            close(sig_pipe[0]);
            close(sig_pipe[1]);
            sig_pipe[0] = -1;
            sig_pipe[1] = -1;
        }
    } else {
        CSILK_LOG_W("Failed to create shutdown signal pipe");
    }

    if (watcher_started) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = handle_shutdown_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGINT, &sa, NULL);
    }

    int run_rc = pico_server_run(srv);

    if (watcher_started) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_DFL;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGINT, &sa, NULL);
    }
    g_sig_write_fd = -1;
    atomic_store(&watcher_ctx.stop, true);
    if (sig_pipe[1] >= 0) {
        unsigned char wake = 0;
        ssize_t       n;
        do {
            n = write(sig_pipe[1], &wake, 1);
        } while (n < 0 && errno == EINTR);
        (void)n;
    }
    if (watcher_started) {
        pthread_join(watcher_thread, NULL);
    }
    if (sig_pipe[0] >= 0) {
        close(sig_pipe[0]);
    }
    if (sig_pipe[1] >= 0) {
        close(sig_pipe[1]);
    }

    pico_server_destroy(srv);
    printf("pico-agent: graceful shutdown complete.\n");
    return run_rc == 0 ? 0 : 1;
}
