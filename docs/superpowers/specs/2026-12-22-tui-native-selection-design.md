# TUI Native Drag Selection Design

## Goal

Allow copying model output in the TUI using terminal-native drag selection. By default the TUI stops capturing mouse events so the terminal owns click/drag selection and copy. Users who prefer mouse-wheel scrolling can restore the previous behavior via a config option.

## Config

Add a boolean config key `tui_mouse_scroll` to `pico_coding_config_t` (default `false`):

- `false` (default): do not enable terminal mouse reporting; terminal-native drag selection works.
- `true`: enable mouse reporting as before (`?1000h`/`?1006h`), restoring mouse-wheel scrolling.

Plumbing and precedence:

- Read from layered config (`.codex/config.toml`, `config.toml`, `config.json`, workspace config, profiles) in `apply_json_layer`.
- Support `-c tui_mouse_scroll=true|false` in `pico_coding_config_apply_override` with the existing boolean spellings (`true`/`false`/`1`/`0`/`on`/`off`). No new CLI short option is added; in particular `-c` keeps its existing dual meaning (`-c key=value` override and bare `-c` continue).
- `pico-agent config set tui_mouse_scroll <bool>` stores a JSON boolean; `config get tui_mouse_scroll`, `config show`, and `config show --json` report it.
- Add `bool enable_mouse_scroll` to `pico_tui_options_t`; `run_interactive_with_opts` passes `cfg.tui_mouse_scroll`.
- Not added to the `/features` modal; read once at TUI startup.

## TUI behavior

`tui_enter_raw_screen(bool enable_mouse_scroll)`:

- When disabled (default): write `\x1b[?1049h\x1b[?2004h\x1b[?1007l`. `?1007l` disables terminal alternate-scroll wheel-to-arrow translation in the alternate screen so stray wheel events do not navigate prompt history.
- When enabled: keep the existing sequence `\x1b[?1049h\x1b[?1000h\x1b[?1006h\x1b[?2004h`.
- Restore path keeps sending `?1006l`, `?1000l`, `?25h`, `?1049l` (harmless when mouse was never enabled) and restores alternate-scroll mode with `?1007h`.

Unchanged behavior:

- Keyboard scrolling: PgUp/PgDn, Alt+Up/Alt+Down, Home/End (plus approval-mode and modal handling).
- Mouse event decoding/dispatch remains in place so wheel scrolling works when the option is enabled.
- `/copy` (OSC52 last assistant reply) and `/export` remain unchanged.

Known limitation: in the alternate screen, native drag selection only covers text currently visible in the viewport. Users must scroll with the keyboard first to select earlier content; `/copy` still copies the full last assistant reply.

## Testing and docs

- `tests/test_cli_vibe.c`: config load sets `tui_mouse_scroll`, override parsing, default `false`.
- `tests/verify_tui.sh` / `tests/verify_tui_e2e.py`: default TUI startup output excludes `?1000h` and `?1006h`; with `-c tui_mouse_scroll=true` it includes them; exit restore still emits `?1006l` and `?1049l`; `config set/get/show` works.
- README: document `tui_mouse_scroll`, native drag selection, and keyboard scrolling.
