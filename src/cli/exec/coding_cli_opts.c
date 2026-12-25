#include "cli/exec/coding_cli_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void
coding_cli_print_exec_usage(void)
{
    printf("Usage: pico-agent exec [resume --last|<id> | review ...] [options] <prompt>\n"
           "Options:\n"
           "  -C, --cd, --cwd <dir>  Workspace directory (default: .)\n"
           "  --add-dir <dir>        Add extra writable directory (repeatable)\n"
           "  -s, --sandbox <mode>   read-only | workspace-write | danger-full-access\n"
           "  -a, --approval <pol>   untrusted | on-request | on-failure | never\n"
           "  --full-auto            Shortcut: --sandbox workspace-write --approval on-request\n"
           "  --auto, --yolo         Shortcut: --sandbox workspace-write --approval never\n"
           "  --approve-for-me       Auto-approve inside workspace-write sandbox (preserves -s)\n"
           "  --dangerously-bypass-approvals-and-sandbox\n"
           "                         Shortcut: --sandbox danger-full-access --approval never\n"
           "  --plan                 Shortcut: --sandbox read-only --approval on-request\n"
           "  --strict-config        Error out on invalid or unrecognized config fields\n"
           "  --ignore-user-config   Do not load user config files (auth.json still used)\n"
           "  --ignore-rules         Do not load execpolicy .rules files or inline rules\n"
           "  --remote <ADDR>        Connect to remote app-server (unix://PATH) or HTTP serve\n"
           "  --remote-auth-token-env <ENV>\n"
           "                         Env var containing Bearer token for remote HTTP mode\n"
           "  -m, --model <name>     Override model name\n"
           "  --provider <id>        Override provider id\n"
           "  --effort <level>       Reasoning effort: auto | minimal | low | medium | high | xhigh\n"
           "  --fast                 Shortcut: enable fast service_tier (priority)\n"
           "  -p, --profile <name>   Load named profile from config.json\n"
           "  -c <key=value>         Override config setting (repeatable)\n"
           "  --max-turns <n>        Max tool-use iterations per segment (default: %d; use -c auto_continue=true to continue across segments)\n"
           "  --config <path>        Path to ai.json config file\n"
           "  --ephemeral            Do not persist session to disk\n"
           "  -o, --output-last-message <file>\n"
           "                         Write final assistant message to file\n"
           "  --output-schema <file> Validate final response against JSON output requirement\n"
           "  --thinking             Enable reasoning/thinking output\n"
           "  --search               Enable web_search / fetch_webpage tools\n"
           "  --no-search            Disable web_search / fetch_webpage tools\n"
           "  -i, --image <path>     Attach image file for Vision analysis (repeatable, max 3)\n"
           "  --color <mode>         auto | always | never\n"
           "  --skip-git-repo-check  Allow running outside a git repository\n"
           "  --json                 Emit NDJSON events on stdout\n"
           "  --experimental-json    Emit Codex-canonical JSONL events (thread/turn/item)\n"
           "  -v, --verbose          Show thinking, tool calls, diffs, and progress on stderr\n"
           "  --help                 Show this help message\n"
           "Tips: Use @path to attach files and $skill-name to invoke local SKILL.md.\n",
           AI_CODING_DEFAULT_MAX_TURNS);
}

void
coding_cli_print_cli_usage(void)
{
    printf("Usage: pico-agent cli [options] [initial prompt]\n"
           "Options:\n"
           "  -C, --cd, --cwd <dir>  Workspace directory (default: .)\n"
           "  --add-dir <dir>        Add extra writable directory (repeatable)\n"
           "  -s, --sandbox <mode>   read-only | workspace-write | danger-full-access\n"
           "  -a, --approval <pol>   untrusted | on-request | on-failure | never\n"
           "  --full-auto            Shortcut: --sandbox workspace-write --approval on-request\n"
           "  --auto, --yolo         Shortcut: --sandbox workspace-write --approval never\n"
           "  --approve-for-me       Auto-approve inside workspace-write sandbox (preserves -s)\n"
           "  --dangerously-bypass-approvals-and-sandbox\n"
           "                         Shortcut: --sandbox danger-full-access --approval never\n"
           "  --plan                 Shortcut: --sandbox read-only --approval on-request\n"
           "  --strict-config        Error out on invalid or unrecognized config fields\n"
           "  --ignore-user-config   Do not load user config files (auth.json still used)\n"
           "  --ignore-rules         Do not load execpolicy .rules files or inline rules\n"
           "  --remote <ADDR>        Connect to remote app-server (unix://PATH) or HTTP serve\n"
           "  --remote-auth-token-env <ENV>\n"
           "                         Env var containing Bearer token for remote HTTP mode\n"
           "  -m, --model <name>     Override model name\n"
           "  --provider <id>        Override provider id\n"
           "  --effort <level>       Reasoning effort: auto | minimal | low | medium | high | xhigh\n"
           "  --fast                 Shortcut: enable fast service_tier (priority)\n"
           "  -p, --profile <name>   Load named profile from config.json\n"
           "  -c <key=value>         Override config setting (repeatable)\n"
           "  --max-turns <n>        Max tool-use iterations per segment (default: %d; use -c auto_continue=true to continue across segments)\n"
           "  --config <path>        Path to ai.json config file\n"
           "  --thinking             Enable reasoning/thinking output\n"
           "  --search               Enable web_search / fetch_webpage tools\n"
           "  --no-search            Disable web_search / fetch_webpage tools\n"
           "  -i, --image <path>     Attach image file for Vision analysis (repeatable, max 3)\n"
           "  --color <mode>         auto | always | never\n"
           "  --skip-git-repo-check  Allow running outside a git repository\n"
           "  --continue, -c         Resume latest session for this workspace\n"
           "  --resume <id>          Resume a specific session by ID or prefix\n"
           "  --ephemeral            Do not persist session to disk\n"
           "  --no-alt-screen        Disable alternate screen mode in TUI (inline scrollback)\n"
           "  --plain                Use line-oriented REPL instead of full-screen TUI\n"
           "  -v, --verbose          Show thinking, tool calls, diffs, and progress on stderr\n"
           "  --help                 Show this help message\n"
           "Commands:\n"
           "  /help /mode /cwd /sandbox /approval /model /provider /effort /thinking\n"
           "  /diff /undo /compact /status /sessions /resume /fork /skills /mcp /retry\n"
           "  /search /fetch /tools /export /copy /init /clear /exit\n"
           "  !<cmd>                 Run shell command directly in workspace\n"
           "  @path / $skill         Attach file or local skill into prompt context\n",
           AI_CODING_DEFAULT_MAX_TURNS);
}

int
coding_cli_parse_opts(int argc, char** argv, cli_opts_t* opts, bool allow_positional)
{
    memset(opts, 0, sizeof(*opts));
    opts->cwd = ".";
    opts->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    opts->approval = AI_APPROVAL_ON_REQUEST;
    opts->max_turns = AI_CODING_DEFAULT_MAX_TURNS;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            opts->help = true;
            return 0;
        } else if ((strcmp(a, "--cwd") == 0 || strcmp(a, "--cd") == 0 || strcmp(a, "-C") == 0) &&
                   i + 1 < argc) {
            opts->cwd = argv[++i];
        } else if (strcmp(a, "--add-dir") == 0 && i + 1 < argc) {
            if (opts->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS) {
                opts->extra_writable_dirs[opts->extra_writable_dir_count++] = argv[++i];
            } else {
                i++;
            }
        } else if ((strcmp(a, "--sandbox") == 0 || strcmp(a, "-s") == 0) && i + 1 < argc) {
            opts->sandbox = ai_sandbox_mode_from_string(argv[++i]);
            opts->has_sandbox = true;
        } else if ((strcmp(a, "--approval") == 0 || strcmp(a, "--ask-for-approval") == 0 ||
                    strcmp(a, "-a") == 0) &&
                   i + 1 < argc) {
            opts->approval = ai_approval_policy_from_string(argv[++i]);
            opts->has_approval = true;
        } else if (strcmp(a, "--full-auto") == 0) {
            opts->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            opts->approval = AI_APPROVAL_ON_REQUEST;
            opts->has_sandbox = true;
            opts->has_approval = true;
        } else if (strcmp(a, "--auto") == 0 || strcmp(a, "--yolo") == 0) {
            opts->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            opts->approval = AI_APPROVAL_NEVER;
            opts->has_sandbox = true;
            opts->has_approval = true;
        } else if (strcmp(a, "--approve-for-me") == 0) {
            opts->approve_for_me = true;
            opts->approval = AI_APPROVAL_NEVER;
            opts->has_approval = true;
            if (!opts->has_sandbox) {
                opts->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
                opts->has_sandbox = true;
            }
        } else if (strcmp(a, "--strict-config") == 0) {
            opts->strict_config = true;
        } else if (strcmp(a, "--ignore-user-config") == 0) {
            opts->ignore_user_config = true;
        } else if (strcmp(a, "--ignore-rules") == 0) {
            opts->ignore_rules = true;
        } else if (strcmp(a, "--no-alt-screen") == 0) {
            opts->no_alt_screen = true;
        } else if (strcmp(a, "--remote") == 0 && i + 1 < argc) {
            opts->remote_url = argv[++i];
        } else if (strcmp(a, "--remote-auth-token-env") == 0 && i + 1 < argc) {
            opts->remote_auth_token_env = argv[++i];
        } else if (strcmp(a, "--dangerously-bypass-approvals-and-sandbox") == 0) {
            opts->sandbox = AI_SANDBOX_DANGER_FULL_ACCESS;
            opts->approval = AI_APPROVAL_NEVER;
            opts->has_sandbox = true;
            opts->has_approval = true;
        } else if (strcmp(a, "--plan") == 0) {
            opts->sandbox = AI_SANDBOX_READ_ONLY;
            opts->approval = AI_APPROVAL_ON_REQUEST;
            opts->has_sandbox = true;
            opts->has_approval = true;
        } else if ((strcmp(a, "--model") == 0 || strcmp(a, "-m") == 0) && i + 1 < argc) {
            opts->model = argv[++i];
        } else if (strcmp(a, "--provider") == 0 && i + 1 < argc) {
            opts->provider = argv[++i];
        } else if (strcmp(a, "--effort") == 0 && i + 1 < argc) {
            opts->reasoning_effort = argv[++i];
        } else if (strcmp(a, "--fast") == 0) {
            opts->fast_mode = true;
        } else if ((strcmp(a, "--profile") == 0 || strcmp(a, "-p") == 0) && i + 1 < argc) {
            opts->profile = argv[++i];
        } else if (strcmp(a, "-c") == 0 && i + 1 < argc && strchr(argv[i + 1], '=') != NULL) {
            if (opts->config_override_count < 32) {
                opts->config_overrides[opts->config_override_count++] = argv[++i];
            } else {
                i++;
            }
        } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            opts->config_path = argv[++i];
        } else if (strcmp(a, "--continue") == 0 || strcmp(a, "-c") == 0) {
            opts->continue_latest = true;
        } else if (strcmp(a, "--resume") == 0 && i + 1 < argc) {
            opts->resume_id = argv[++i];
        } else if (strcmp(a, "--worktree") == 0 || strcmp(a, "-w") == 0) {
            opts->use_worktree = true;
            if (i + 1 < argc && argv[i + 1][0] != '-' &&
                strcmp(a, "--worktree") == 0 && opts->prompt == NULL && i + 2 < argc) {
                opts->worktree_name = argv[++i];
            }
        } else if (strncmp(a, "--worktree=", 11) == 0) {
            opts->use_worktree = true;
            if (a[11]) {
                opts->worktree_name = a + 11;
            }
        } else if (strcmp(a, "--worktree-base") == 0 && i + 1 < argc) {
            opts->use_worktree = true;
            opts->worktree_base = argv[++i];
        } else if (strcmp(a, "--ephemeral") == 0) {
            opts->ephemeral = true;
        } else if ((strcmp(a, "--output-last-message") == 0 || strcmp(a, "-o") == 0) &&
                   i + 1 < argc) {
            opts->output_last_message = argv[++i];
        } else if (strcmp(a, "--output-schema") == 0 && i + 1 < argc) {
            opts->output_schema_path = argv[++i];
        } else if (strcmp(a, "--max-turns") == 0 && i + 1 < argc) {
            int mt = atoi(argv[++i]);
            if (mt > 0 && mt <= AI_CODING_MAX_TURNS_LIMIT) {
                opts->max_turns = mt;
                opts->has_max_turns = true;
            }
        } else if (strcmp(a, "--json") == 0) {
            opts->json_output = true;
        } else if (strcmp(a, "--experimental-json") == 0 || strcmp(a, "--codex-events") == 0) {
            opts->json_output = true;
            opts->codex_events = true;
        } else if (strcmp(a, "--thinking") == 0) {
            opts->enable_thinking = true;
            opts->has_thinking = true;
        } else if (strcmp(a, "--search") == 0 || strcmp(a, "--web-search") == 0) {
            opts->enable_web_search = true;
            opts->has_web_search = true;
        } else if (strcmp(a, "--no-search") == 0 || strcmp(a, "--no-web-search") == 0) {
            opts->enable_web_search = false;
            opts->has_web_search = true;
        } else if ((strcmp(a, "-i") == 0 || strcmp(a, "--image") == 0) && i + 1 < argc) {
            if (opts->image_count < AI_VISION_MAX_IMAGES) {
                opts->image_paths[opts->image_count++] = argv[++i];
            } else {
                i++;
            }
        } else if (strcmp(a, "--color") == 0 && i + 1 < argc) {
            opts->color_mode = argv[++i];
        } else if (strcmp(a, "--skip-git-repo-check") == 0) {
            opts->skip_git_repo_check = true;
        } else if (strcmp(a, "--plain") == 0) {
            opts->plain = true;
        } else if (strcmp(a, "-v") == 0 || strcmp(a, "--verbose") == 0) {
            opts->verbose = true;
        } else if (allow_positional && !opts->prompt) {
            opts->prompt = a;
        } else {
            fprintf(stderr, "Unknown option: %s\n", a);
            return -1;
        }
    }
    return 0;
}
