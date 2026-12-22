# TUI Native Drag Selection Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Allow terminal-native drag selection in the TUI by disabling mouse reporting by default, with an opt-in `tui_mouse_scroll` config key that restores wheel scrolling.

**Architecture:** Add a boolean `tui_mouse_scroll` to `pico_coding_config_t` (default `false`) with layered JSON/TOML config, `-c` override, and `config get/set/show` support. Pass it as `enable_mouse_scroll` in `pico_tui_options_t` to `pico_tui_run`, store it on `tui_app_t`, and select the terminal mouse-reporting escape sequence in `tui_enter_raw_screen()`. Restore terminal mode 1007 on exit while keeping existing 1006/1000/2004/1049 restoration.

**Tech Stack:** C23, CMake, termios/ANSI escape sequences, POSIX PTY test harness (Python), existing `csilk_json_t` config store.

---

## File Structure

- `src/cli/coding_config.h` — add `bool tui_mouse_scroll` to the public config struct.
- `src/cli/coding_config.c` — parse `tui_mouse_scroll` from JSON layers and `-c key=value` overrides.
- `src/cli/coding_cli.c` — expose the key in `config get/set/show`, and pass `cfg.tui_mouse_scroll` into TUI options.
- `src/cli/coding_tui.h` — add `bool enable_mouse_scroll` to `pico_tui_options_t`.
- `src/cli/coding_tui.c` — gate `?1000h`/`?1006h` mouse reporting on the option, keep keyboard/wheel dispatch unchanged, restore mode 1007 on exit.
- `tests/test_cli_vibe.c` — config default/load/override unit assertions.
- `tests/verify_tui.sh` — CLI config assertions plus PTY startup/restore assertions (default off, opt-in on).
- `README.md` — document native selection, keyboard scrolling, `/copy`, and the `tui_mouse_scroll` opt-in.

---

### Task 1: Add `tui_mouse_scroll` config option and CLI config commands

**Files:**
- Modify: `src/cli/coding_config.h:29-31`
- Modify: `src/cli/coding_config.c:328-333`, `src/cli/coding_config.c:1498-1512`
- Modify: `src/cli/coding_cli.c:3454-3456`, `src/cli/coding_cli.c:3681-3687`, `src/cli/coding_cli.c:3780-3787`, `src/cli/coding_cli.c:3812-3818`
- Test: `tests/test_cli_vibe.c:333-368`
- Test: `tests/verify_tui.sh:500-515`

- [ ] **Step 1: Write the failing unit and CLI configuration tests**

In `tests/test_cli_vibe.c`, replace the extended-config block (lines 344-369) with the following (adds a default-false check, `tui_mouse_scroll:true` in the JSON file, and override assertions):

```c
    /* 10. Extended config.json fields & -c overrides */
    char cfg_home[512];
    snprintf(cfg_home, sizeof(cfg_home), "%s/home", ws);
    mkdir(cfg_home, 0700);
    setenv("PICO_AGENT_HOME", cfg_home, 1);
    pico_coding_config_t defcfg;
    pico_coding_config_load(ws, NULL, &defcfg);
    assert(!defcfg.tui_mouse_scroll);
    char ext_cfg_path[600];
    snprintf(ext_cfg_path, sizeof(ext_cfg_path), "%s/config.json", cfg_home);
    const char* ext_cfg =
        "{\"web_search\":true,\"auto_compact_pct\":75,\"bell\":true,\"tui_mouse_scroll\":true,"
        "\"notify\":\"echo done\","
        "\"shell_environment_policy\":{\"inherit\":\"none\",\"include\":[\"FOO\"],\"exclude\":[\"BAR\"],\"set\":{\"BAZ\":\"1\"}}}";
    write_file(ext_cfg_path, ext_cfg, strlen(ext_cfg));
    pico_coding_config_t ecfg;
    pico_coding_config_load(ws, NULL, &ecfg);
    assert(ecfg.has_web_search && ecfg.web_search);
    assert(ecfg.auto_compact_pct == 75);
    assert(ecfg.has_bell && ecfg.bell);
    assert(ecfg.tui_mouse_scroll);
    assert(strcmp(ecfg.notify_cmd, "echo done") == 0);
    assert(ecfg.has_env_policy && ecfg.env_policy.mode == AI_ENV_POLICY_NONE);
    assert(ecfg.env_policy.include_count == 1 && strcmp(ecfg.env_policy.include[0], "FOO") == 0);
    assert(ecfg.env_policy.exclude_count == 1 && strcmp(ecfg.env_policy.exclude[0], "BAR") == 0);
    assert(ecfg.env_policy.set_count == 1 && strcmp(ecfg.env_policy.set_keys[0], "BAZ") == 0);
    assert(pico_coding_config_apply_override(&ecfg, "web_search=false") == 0 && !ecfg.web_search);
    assert(pico_coding_config_apply_override(&ecfg, "auto_compact_pct=0") == 0 && ecfg.auto_compact_pct == -1);
    assert(pico_coding_config_apply_override(&ecfg, "bell=off") == 0 && !ecfg.bell);
    assert(pico_coding_config_apply_override(&ecfg, "tui_mouse_scroll=false") == 0 && !ecfg.tui_mouse_scroll);
    assert(pico_coding_config_apply_override(&ecfg, "tui_mouse_scroll=on") == 0 && ecfg.tui_mouse_scroll);
    assert(pico_coding_config_apply_override(&ecfg, "tui_mouse_scroll=maybe") != 0);
    assert(pico_coding_config_apply_override(&ecfg, "env_policy=all") == 0 && ecfg.env_policy.mode == AI_ENV_POLICY_ALL);
    assert(pico_coding_config_apply_override(&ecfg, "auto_compact_pct=10") != 0);
    unsetenv("PICO_AGENT_HOME");
```

In `tests/verify_tui.sh`, in the Python subcommand test block right after the `config get model` assertion (around line 503), insert:

```python
        # config tui_mouse_scroll bool set/get/show
        r = subprocess.run([bin_path, "config", "set", "tui_mouse_scroll", "true"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "config", "get", "tui_mouse_scroll", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout.strip() == "true", r.stdout
        r = subprocess.run([bin_path, "config", "show", "-C", ws, "--json"], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and json.loads(r.stdout)["tui_mouse_scroll"] is True, r.stdout
        r = subprocess.run([bin_path, "config", "show", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and "tui_mouse_scroll:" in r.stdout and "on" in r.stdout, r.stdout
        r = subprocess.run([bin_path, "config", "set", "tui_mouse_scroll", "false"], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([bin_path, "config", "get", "tui_mouse_scroll", "-C", ws], env=env, capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout.strip() == "false", r.stdout
```

- [ ] **Step 2: Run tests to verify they fail**

Run: `./tests/verify_tui.sh`
Expected: `[1/6] Compiling & running tests/test_cli_vibe.c...` fails with a compiler error mentioning `tui_mouse_scroll` (no member named `tui_mouse_scroll` in `pico_coding_config_t`).

- [ ] **Step 3: Implement the config field, parsing, overrides, and CLI config output**

In `src/cli/coding_config.h`, add `tui_mouse_scroll` after `bell`:

```c
    bool                  has_bell;
    bool                  bell;
    bool                  tui_mouse_scroll;
```

In `src/cli/coding_config.c`, in `apply_json_layer` after the `bell` block (line 328-333), add:

```c
    const csilk_json_t* tms = csilk_json_get(obj, "tui_mouse_scroll");
    if (tms && csilk_json_is_bool(tms)) {
        cfg->tui_mouse_scroll = csilk_json_bool_value(tms);
    }
```

In `src/cli/coding_config.c`, in `pico_coding_config_apply_override` after the `bell` block (ends at line 1512), add:

```c
    if (strcmp(key, "tui_mouse_scroll") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            cfg->tui_mouse_scroll = true;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->tui_mouse_scroll = false;
            return 0;
        }
        return -1;
    }
```

In `src/cli/coding_cli.c`, in `pico_cli_run_config` `get` (after the `bell` line at 3455), add:

```c
        else if (strcmp(key, "tui_mouse_scroll") == 0) printf("%s\n", cfg.tui_mouse_scroll ? "true" : "false");
```

In `src/cli/coding_cli.c`, in `config set` (expand the bool branch around line 3681):

```c
        } else if (strcmp(key, "web_search") == 0 || strcmp(key, "bell") == 0 ||
                   strcmp(key, "thinking") == 0 || strcmp(key, "enable_thinking") == 0 ||
                   strcmp(key, "tui_mouse_scroll") == 0) {
```

In `src/cli/coding_cli.c`, in `config show --json` after `csilk_json_add_bool(o, "bell", ...)` (line 3780), add:

```c
        csilk_json_add_bool(o, "tui_mouse_scroll", cfg.tui_mouse_scroll);
```

In `src/cli/coding_cli.c`, in `config show` text after the `bell:` printf (line 3810-3811 area), add:

```c
    printf("  tui_mouse_scroll:  %s\n", cfg.tui_mouse_scroll ? "on" : "off");
```

- [ ] **Step 4: Run tests to verify they pass**

Run: `cmake --build build -j && ./tests/verify_tui.sh`
Expected: build succeeds, `ALL test_cli_vibe assertions PASSED`, PTY/CLI subcommand/E2E tests pass (final line ends with `ALL TUI E2E TESTS PASSED` or equivalent success summary; exit code 0).

- [ ] **Step 5: Commit**

```bash
git add src/cli/coding_config.h src/cli/coding_config.c src/cli/coding_cli.c tests/test_cli_vibe.c tests/verify_tui.sh
git commit -m "feat(config): ✨ add tui_mouse_scroll config option"
```

---

### Task 2: Disable mouse reporting by default in the TUI and add PTY tests

**Files:**
- Modify: `src/cli/coding_tui.h:19-23`
- Modify: `src/cli/coding_tui.c:680-695`, `src/cli/coding_tui.c:811-814`, `src/cli/coding_tui.c:6879-6915`, `src/cli/coding_tui.c:6973`, `src/cli/coding_tui.c:7781-7782`, `src/cli/coding_tui.c:7833`
- Modify: `src/cli/coding_cli.c:1953-1959`
- Test: `tests/verify_tui.sh:95-105`, `tests/verify_tui.sh:255-305`

- [ ] **Step 1: Write the failing PTY tests**

In `tests/verify_tui.sh` Test 1, after the initial header assertions (after line 100), add:

```python
    assert "\x1b[?1000h" not in buf, "Default TUI must not enable mouse reporting (native drag selection)"
    assert "\x1b[?1006h" not in buf, "Default TUI must not enable SGR mouse reporting"
    assert "\x1b[?2004h" in buf, "Bracketed paste should still be enabled"
    assert "\x1b[?1007l" in buf, "Alt-screen wheel-to-arrow should be disabled for native selection"
```

In Test 1 before `print("PTY command/vibe/resize/exit test PASSED.")`, extend the exit assertions with:

```python
    assert "\x1b[?1007h" in buf, "TUI did not restore alternate-screen scroll mode on exit"
```

After Test 2's `print("PTY Ctrl+D exit test PASSED.")` and before Test 3, add Test 2b:

```python
    # Test 2b: Opt-in mouse reporting with -c tui_mouse_scroll=true
    master2b, slave2b = pty.openpty()
    set_winsize(slave2b, 24, 80)
    proc2b = subprocess.Popen(
        [f"{root}/build/pico-agent", "cli", "--cwd", root, "-c", "tui_mouse_scroll=true"],
        stdin=slave2b,
        stdout=slave2b,
        stderr=slave2b,
        close_fds=True,
        preexec_fn=os.setsid,
        env=env,
    )
    os.close(slave2b)
    out2b = read_for(master2b, 0.5)
    assert "\x1b[?1049h" in out2b, "Opt-in TUI did not enter alternate screen"
    assert "\x1b[?1000h" in out2b and "\x1b[?1006h" in out2b, "Opt-in TUI did not enable mouse reporting"
    assert "pico-agent TUI" in out2b, "Opt-in TUI did not render header"
    os.write(master2b, b"/exit\r")
    tail2b = read_for(master2b, 0.6)
    out2b += tail2b
    os.close(master2b)
    rc2b = proc2b.wait(timeout=5)
    assert rc2b == 0, f"Opt-in TUI exited with {rc2b}"
    assert "\x1b[?1049l" in out2b and "\x1b[?1006l" in out2b, "Opt-in TUI did not restore terminal"
    print("PTY opt-in mouse reporting test PASSED.")
```

Also verify default Ctrl+D exit restores 1007 in Test 2 by adding after its `?1049l` assert:

```python
    assert "\x1b[?1007h" in out2, "TUI Ctrl+D did not restore alternate-screen scroll mode"
```

- [ ] **Step 2: Run tests to verify they fail**

Run: `./tests/verify_tui.sh`
Expected: `[2/6] Testing full-screen TUI inside a real PTY...` fails with `AssertionError: Default TUI must not enable mouse reporting (native drag selection)`.

- [ ] **Step 3: Implement the option plumbing and terminal escape changes**

In `src/cli/coding_tui.h`, add to `pico_tui_options_t` after `enable_bell`:

```c
    bool                 enable_bell;
    bool                 enable_mouse_scroll;
```

In `src/cli/coding_cli.c`, in `run_interactive_with_opts` TUI options initializer after `.enable_bell = cfg.has_bell ? cfg.bell : false,`, add:

```c
            .enable_mouse_scroll = cfg.tui_mouse_scroll,
```

In `src/cli/coding_tui.c`, add a field to `tui_app_t` after `enable_bell` (line 813):

```c
    bool          enable_bell;
    bool          mouse_scroll_enabled;
```

In `src/cli/coding_tui.c`, change `tui_restore_terminal` escape sequence (line 686) to restore mode 1007:

```c
    const char* seq = "\x1b[?2026l\x1b[?2004l\x1b[?1006l\x1b[?1000l\x1b[?1007h\x1b[?25h\x1b[?1049l";
```

In `src/cli/coding_tui.c`, change `tui_enter_raw_screen` signature and final enter sequence (lines 6879-6915):

```c
static void
tui_enter_raw_screen(bool enable_mouse_scroll)
{
    struct termios raw = g_orig_termios;
    raw.c_iflag &= ~(unsigned long)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    raw.c_oflag &= ~(unsigned long)OPOST;
    raw.c_lflag &= ~(unsigned long)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    raw.c_cflag &= ~(unsigned long)(CSIZE | PARENB);
    raw.c_cflag |= CS8;
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;

    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == 0) {
        g_term_raw_active = 1;
        int saved_err = dup(STDERR_FILENO);
        if (saved_err >= 0) {
            int ffl = fcntl(saved_err, F_GETFD, 0);
            if (ffl >= 0) {
                (void)fcntl(saved_err, F_SETFD, ffl | FD_CLOEXEC);
            }
            int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
            if (devnull >= 0) {
                if (dup2(devnull, STDERR_FILENO) == 0) {
                    g_orig_stderr_fd = saved_err;
                } else {
                    close(saved_err);
                }
                close(devnull);
            } else {
                close(saved_err);
            }
        }
        const char* enter = enable_mouse_scroll
                                ? "\x1b[?1049h\x1b[?1000h\x1b[?1006h\x1b[?2004h"
                                : "\x1b[?1049h\x1b[?2004h\x1b[?1007l";
        ssize_t     r = write(STDOUT_FILENO, enter, strlen(enter));
        (void)r;
    }
}
```

In `src/cli/coding_tui.c`, in `tui_open_external_editor` after the editor exits (line 6973), pass the stored setting:

```c
    tui_enter_raw_screen(app->mouse_scroll_enabled);
```

In `src/cli/coding_tui.c`, in `pico_tui_run` after `app.enable_bell = opts->enable_bell;` (line 7781), add:

```c
    app.mouse_scroll_enabled = opts->enable_mouse_scroll;
```

In `src/cli/coding_tui.c`, in `pico_tui_run` initial enter call (line 7833), change to:

```c
    tui_enter_raw_screen(app.mouse_scroll_enabled);
```

- [ ] **Step 4: Run tests to verify they pass**

Run: `cmake --build build -j && ./tests/verify_tui.sh`
Expected: build succeeds; output includes `PTY command/vibe/resize/exit test PASSED.`, `PTY Ctrl+D exit test PASSED.`, `PTY opt-in mouse reporting test PASSED.`; exit code 0.

- [ ] **Step 5: Commit**

```bash
git add src/cli/coding_tui.h src/cli/coding_tui.c src/cli/coding_cli.c tests/verify_tui.sh
git commit -m "feat(tui): ✨ enable terminal-native drag selection by default"
```

---

### Task 3: Document native selection and `tui_mouse_scroll`

**Files:**
- Modify: `README.md:180`

- [ ] **Step 1: Add the README documentation bullet**

In `README.md`, in the `### Interactive TUI Highlights` list, insert a new bullet immediately after the `- **Keybindings:** ...` bullet:

```markdown
- **Selection & scrolling:** Terminal-native drag selection is enabled by default (mouse reporting is off). Scroll with `PgUp`/`PgDn`, `Alt+↑`/`Alt+↓`, or `Home`/`End`, and use `/copy` to copy the full last assistant reply. Alternate-screen drag selects only the visible viewport; set `tui_mouse_scroll=true` via `pico-agent config set tui_mouse_scroll true` or `-c tui_mouse_scroll=true` to restore mouse-wheel scrolling (this disables native drag selection).
```

- [ ] **Step 2: Verify the documentation**

Run: `grep -n "tui_mouse_scroll" README.md`
Expected: one matching line containing the new Selection & scrolling bullet.

- [ ] **Step 3: Run the full verification suite**

Run:
```bash
cmake --build build -j
./tests/verify_tui.sh
./tests/verify_commit1.sh
./tests/verify_commit2.sh
```
Expected: all commands exit 0 with passing summaries.

- [ ] **Step 4: Commit**

```bash
git add README.md
git commit -m "docs(readme): 📝 document TUI native drag selection"
```
