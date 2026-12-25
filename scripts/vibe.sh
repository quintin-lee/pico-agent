#!/usr/bin/env bash
# Quiet build, test, and verification wrapper for pico-agent (low-token output for vibe coding).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build}"

# shellcheck source=scripts/lib/vibe_common.sh
source "$ROOT/scripts/lib/vibe_common.sh"
# shellcheck source=scripts/lib/vibe_targets.sh
source "$ROOT/scripts/lib/vibe_targets.sh"

VIBE_FAILED_STEPS=()
VIBE_STEP_PASSED=0
VIBE_STEP_TOTAL=0
VIBE_SUITE_T0="$(vibe_now_ms)"

vibe_usage() {
  cat <<'EOF'
Usage: ./scripts/vibe.sh [global-opts] <command> [args...]

Global options:
  -v, --verbose          Print full command log output
  --strict               Fail on compiler warnings (and guard soft warnings)
  --max-lines <N>        Cap failure diagnostic lines (default: 60)

Commands:
  build [--reconfigure] [--sanitize <OFF|ON|list>]
                         Quiet C23 build (reconfigures only when needed)
  test|verify [--no-build] [--fail-fast|-x] [--list] <targets|smoke|main|all...>
                         Build (unless --no-build) and run tests/e2e/verify_*.sh
  unit [--no-build] [--fail-fast|-x] <unit_names...>
                         Compile & run tests/unit/test_<name>.c quietly
  sanitize|san|asan [--no-restore] [--fail-fast|-x] <targets|smoke|main...>
                         Run verify targets with ASan/LSan/UBSan and restore default build
  web                    Quiet web build (npm --prefix web run build)
  desktop [--test]       Quiet Rust cargo check (or cargo test with --test)
  guard|size [--all]     Check AGENTS.md file-size thresholds (changed files by default)
  auto|changed [--base <ref>] [--dry-run] [--with-san] [--fail-fast|-x]
                         Detect changed files and run guard + matching checks
  run [--label <name>] -- <cmd...>
                         Run any command quietly with bounded failure extraction
  list                   List presets, verify targets, unit targets, and aliases
  help|-h|--help         Show this help
EOF
}

vibe_record_step() {
  local name="$1"
  local rc="$2"
  VIBE_STEP_TOTAL=$((VIBE_STEP_TOTAL + 1))
  if [[ "$rc" -eq 0 ]]; then
    VIBE_STEP_PASSED=$((VIBE_STEP_PASSED + 1))
  else
    VIBE_FAILED_STEPS+=("$name")
  fi
}

vibe_print_summary() {
  local t1 dur
  t1="$(vibe_now_ms)"
  dur="$(vibe_fmt_dur_ms "$((t1 - VIBE_SUITE_T0))")"
  if [[ "${#VIBE_FAILED_STEPS[@]}" -eq 0 ]]; then
    printf 'SUMMARY PASS %d/%d (%s)\n' "$VIBE_STEP_PASSED" "$VIBE_STEP_TOTAL" "$dur"
    return 0
  fi
  printf 'SUMMARY FAIL %d/%d failed=[%s] (%s)\n' \
    "$VIBE_STEP_PASSED" "$VIBE_STEP_TOTAL" "${VIBE_FAILED_STEPS[*]}" "$dur"
  return 1
}

vibe_run_one_unit() {
  local unit_name="$1"
  local src="$ROOT/tests/unit/test_${unit_name}.c"
  local bin="/tmp/pico-vibe-unit-${unit_name}-$$"
  (
    set -euo pipefail
    cd "$ROOT"
    # shellcheck source=tests/common/unit_test_helper.sh
    source "$ROOT/tests/common/unit_test_helper.sh"
    trap 'rm -f "$bin" "${bin}.real"' EXIT
    pico_build_unit_test "$src" "$bin"
    "$bin"
  )
}

vibe_san_wrap_main_bin() {
  local bin="$BUILD_DIR/pico-agent"
  local real_bin="${bin}.real"
  local san_preload
  san_preload="$(gcc -print-file-name=libasan.so 2>/dev/null || true)"
  if [[ -n "$san_preload" && -f "$san_preload" && -f "$bin" && ! -f "$real_bin" ]]; then
    mv "$bin" "$real_bin"
    cat >"$bin" <<WRAP
#!/usr/bin/env bash
case ":\${LD_PRELOAD:-}:" in
  *":$san_preload:"*) exec "$real_bin" "\$@" ;;
  *) exec env LD_PRELOAD="$san_preload\${LD_PRELOAD:+:\$LD_PRELOAD}" "$real_bin" "\$@" ;;
esac
WRAP
    chmod +x "$bin"
  fi
}

vibe_san_unwrap_main_bin() {
  if [[ -f "$BUILD_DIR/pico-agent.real" ]]; then
    mv -f "$BUILD_DIR/pico-agent.real" "$BUILD_DIR/pico-agent"
  fi
}

vibe_run_one_verify() {
  local target="$1"
  local with_san="$2"
  if [[ "$with_san" -eq 1 ]]; then
    # Only wrap sanitized binaries (unit test ELFs via pico_build_unit_test and
    # build/pico-agent here) rather than setting LD_PRELOAD on the outer bash shell,
    # so host tools like gcc/ld/git/python3 are never injected with libasan/LSan.
    vibe_san_wrap_main_bin
    local real_list rc=0
    real_list="$(mktemp /tmp/pico-san-reals-XXXXXX)"
    ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
    UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1" \
    PICO_SAN_REAL_LIST="$real_list" \
      bash "$ROOT/tests/e2e/verify_${target}.sh" || rc=$?
    if [[ -f "$real_list" ]]; then
      local real_path
      while IFS= read -r real_path; do
        [[ -n "$real_path" ]] && rm -f "$real_path"
      done <"$real_list"
      rm -f "$real_list"
    fi
    return "$rc"
  else
    bash "$ROOT/tests/e2e/verify_${target}.sh"
  fi
}

vibe_parse_global() {
  VIBE_REST=()
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --)
        VIBE_REST+=("$@")
        break
        ;;
      -v|--verbose)
        VIBE_VERBOSE=1
        shift
        ;;
      --strict)
        VIBE_STRICT=1
        shift
        ;;
      --max-lines)
        if [[ $# -lt 2 || -z "$2" ]]; then
          echo "Error: --max-lines requires a numeric argument" >&2
          exit 1
        fi
        VIBE_MAX_LINES="$2"
        shift 2
        ;;
      *)
        VIBE_REST+=("$1")
        shift
        ;;
    esac
  done
}

cmd_build() {
  local reconfigure=0 sanitize_req="OFF"
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --reconfigure) reconfigure=1; shift ;;
      --sanitize)
        if [[ $# -lt 2 || -z "$2" ]]; then
          echo "Error: --sanitize requires an argument (OFF|ON|list)" >&2
          exit 1
        fi
        sanitize_req="$2"; shift 2 ;;
      *) echo "Unknown build option: $1" >&2; return 1 ;;
    esac
  done
  vibe_cmake_build "$sanitize_req" "$reconfigure" "build"
}

cmd_test() {
  local no_build=0 fail_fast=0
  local -a targets=()
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --no-build) no_build=1; shift ;;
      --fail-fast|-x) fail_fast=1; shift ;;
      --list) vibe_list_targets; return 0 ;;
      *) targets+=("$1"); shift ;;
    esac
  done
  if [[ "${#targets[@]}" -eq 0 ]]; then
    echo "Error: specify at least one verify target or preset (smoke|main|all)" >&2
    vibe_list_targets >&2
    return 1
  fi
  vibe_expand_verify_targets "${targets[@]}" || return 1

  if [[ "$no_build" -eq 0 ]]; then
    local brc=0
    vibe_cmake_build "OFF" 0 "build" || brc=$?
    vibe_record_step "build" "$brc"
    if [[ "$brc" -ne 0 ]]; then
      vibe_print_summary || true
      return "$brc"
    fi
  fi

  local t rc
  for t in "${VIBE_RESOLVED_TARGETS[@]}"; do
    rc=0
    vibe_run_quiet "verify:${t}" test -- vibe_run_one_verify "$t" 0 || rc=$?
    vibe_record_step "verify:${t}" "$rc"
    if [[ "$rc" -ne 0 && "$fail_fast" -eq 1 ]]; then
      break
    fi
  done

  if [[ "$VIBE_STEP_TOTAL" -gt 1 ]]; then
    vibe_print_summary
  else
    [[ "${#VIBE_FAILED_STEPS[@]}" -eq 0 ]]
  fi
}

cmd_unit() {
  local no_build=0 fail_fast=0
  local -a raw_units=()
  local -a units=()
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --no-build) no_build=1; shift ;;
      --fail-fast|-x) fail_fast=1; shift ;;
      *) raw_units+=("$1"); shift ;;
    esac
  done
  if [[ "${#raw_units[@]}" -eq 0 ]]; then
    echo "Error: specify at least one unit test name" >&2
    vibe_list_targets >&2
    return 1
  fi
  local u resolved
  for u in "${raw_units[@]}"; do
    resolved="$(vibe_resolve_unit_target "$u")" || return 1
    units+=("$resolved")
  done

  if [[ "$no_build" -eq 0 ]]; then
    local brc=0
    vibe_cmake_build "OFF" 0 "build" || brc=$?
    vibe_record_step "build" "$brc"
    if [[ "$brc" -ne 0 ]]; then
      vibe_print_summary || true
      return "$brc"
    fi
  fi

  local rc
  for u in "${units[@]}"; do
    rc=0
    vibe_run_quiet "unit:${u}" test -- vibe_run_one_unit "$u" || rc=$?
    vibe_record_step "unit:${u}" "$rc"
    if [[ "$rc" -ne 0 && "$fail_fast" -eq 1 ]]; then
      break
    fi
  done

  if [[ "$VIBE_STEP_TOTAL" -gt 1 ]]; then
    vibe_print_summary
  else
    [[ "${#VIBE_FAILED_STEPS[@]}" -eq 0 ]]
  fi
}

VIBE_SAN_RESTORE_NEEDED=0

vibe_san_restore() {
  local saved_rc=$?
  trap - EXIT
  if [[ "$VIBE_SAN_RESTORE_NEEDED" -eq 1 ]]; then
    VIBE_SAN_RESTORE_NEEDED=0
    local rrc=0
    vibe_cmake_build "OFF" 0 "restore-build" || rrc=$?
    if [[ "$rrc" -ne 0 && "$saved_rc" -eq 0 ]]; then
      saved_rc=$rrc
    fi
  fi
  return "$saved_rc"
}

cmd_sanitize() {
  local no_restore=0 fail_fast=0
  local -a targets=()
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --no-restore) no_restore=1; shift ;;
      --fail-fast|-x) fail_fast=1; shift ;;
      *) targets+=("$1"); shift ;;
    esac
  done
  if [[ "${#targets[@]}" -eq 0 ]]; then
    echo "Error: specify at least one target or preset (e.g. compact, smoke)" >&2
    return 1
  fi
  vibe_expand_verify_targets "${targets[@]}" || return 1

  local orig_san
  orig_san="$(vibe_cache_sanitize_flags "$BUILD_DIR")"
  VIBE_SAN_RESTORE_NEEDED=0
  if [[ "$no_restore" -eq 0 && -z "$orig_san" ]]; then
    VIBE_SAN_RESTORE_NEEDED=1
  fi
  trap vibe_san_restore EXIT

  local brc=0
  vibe_cmake_build "ON" 0 "build-san" || brc=$?
  vibe_record_step "build-san" "$brc"
  if [[ "$brc" -ne 0 ]]; then
    vibe_print_summary || true
    vibe_san_restore || true
    return "$brc"
  fi

  local t rc
  for t in "${VIBE_RESOLVED_TARGETS[@]}"; do
    rc=0
    vibe_run_quiet "san:${t}" test -- vibe_run_one_verify "$t" 1 || rc=$?
    vibe_record_step "san:${t}" "$rc"
    if [[ "$rc" -ne 0 && "$fail_fast" -eq 1 ]]; then
      break
    fi
  done

  local src=0
  vibe_print_summary || src=$?
  if [[ "$VIBE_SAN_RESTORE_NEEDED" -eq 1 ]]; then
    VIBE_SAN_RESTORE_NEEDED=0
    trap - EXIT
    local rrc=0
    vibe_cmake_build "OFF" 0 "restore-build" || rrc=$?
    if [[ "$rrc" -ne 0 && "$src" -eq 0 ]]; then
      src=$rrc
    fi
  else
    trap - EXIT
  fi
  return "$src"
}

cmd_web() {
  if [[ ! -d "$ROOT/web/node_modules" ]]; then
    echo "SKIP web (web/node_modules not found)"
    return 0
  fi
  local rc=0
  vibe_run_quiet "web-test" test -- npm --prefix "$ROOT/web" run test || rc=$?
  vibe_run_quiet "web" web -- npm --prefix "$ROOT/web" run build || rc=$?
  return "$rc"
}

cmd_desktop() {
  local run_test=0
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --test) run_test=1; shift ;;
      *) echo "Unknown desktop option: $1" >&2; return 1 ;;
    esac
  done
  if ! command -v cargo >/dev/null 2>&1; then
    echo "SKIP desktop (cargo not found)"
    return 0
  fi
  if [[ "$run_test" -eq 1 ]]; then
    vibe_run_quiet "desktop-test" rust -- cargo test --manifest-path "$ROOT/desktop/src-tauri/Cargo.toml"
  else
    vibe_run_quiet "desktop" rust -- cargo check --manifest-path "$ROOT/desktop/src-tauri/Cargo.toml"
  fi
}

cmd_guard() {
  local mode_all=0
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --all) mode_all=1; shift ;;
      *) echo "Unknown guard option: $1" >&2; return 1 ;;
    esac
  done
  vibe_check_guard "$mode_all" "$VIBE_STRICT"
}

cmd_auto() {
  local base_ref="" dry_run=0 with_san=0 fail_fast=0
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --base)
        if [[ $# -lt 2 || -z "$2" ]]; then
          echo "Error: --base requires a git ref" >&2
          return 1
        fi
        base_ref="$2"; shift 2 ;;
      --dry-run) dry_run=1; shift ;;
      --with-san) with_san=1; shift ;;
      --fail-fast|-x) fail_fast=1; shift ;;
      *) echo "Unknown auto option: $1" >&2; return 1 ;;
    esac
  done

  vibe_detect_changed_targets "$base_ref"
  local plan_parts=()
  [[ "$VIBE_AUTO_BUILD" -eq 1 ]] && plan_parts+=("build")
  if [[ "${#VIBE_AUTO_TESTS[@]}" -gt 0 ]]; then
    plan_parts+=("test:[${VIBE_AUTO_TESTS[*]}]")
  fi
  [[ "$VIBE_AUTO_WEB" -eq 1 ]] && plan_parts+=("web")
  [[ "$VIBE_AUTO_DESKTOP" -eq 1 ]] && plan_parts+=("desktop")
  if [[ "$with_san" -eq 1 && "${#VIBE_AUTO_TESTS[@]}" -gt 0 ]]; then
    plan_parts+=("san:[${VIBE_AUTO_TESTS[*]}]")
  fi

  if [[ "$dry_run" -eq 1 ]]; then
    if [[ "${#plan_parts[@]}" -eq 0 ]]; then
      printf 'PLAN (%d changed files): guard-only (no build/test targets matched)\n' "${#VIBE_AUTO_FILES[@]}"
    else
      printf 'PLAN (%d changed files): guard %s\n' "${#VIBE_AUTO_FILES[@]}" "${plan_parts[*]}"
    fi
    return 0
  fi

  local rc=0
  vibe_check_guard 0 "$VIBE_STRICT" || rc=$?
  vibe_record_step "guard" "$rc"
  if [[ "$rc" -ne 0 && "$fail_fast" -eq 1 ]]; then
    vibe_print_summary || true
    return "$rc"
  fi

  if [[ "$VIBE_AUTO_BUILD" -eq 1 ]]; then
    rc=0
    vibe_cmake_build "OFF" 0 "build" || rc=$?
    vibe_record_step "build" "$rc"
    if [[ "$rc" -ne 0 ]]; then
      [[ "$fail_fast" -eq 1 ]] && { vibe_print_summary || true; return "$rc"; }
    else
      local t
      for t in "${VIBE_AUTO_TESTS[@]}"; do
        rc=0
        vibe_run_quiet "verify:${t}" test -- vibe_run_one_verify "$t" 0 || rc=$?
        vibe_record_step "verify:${t}" "$rc"
        if [[ "$rc" -ne 0 && "$fail_fast" -eq 1 ]]; then
          vibe_print_summary || true
          return "$rc"
        fi
      done
    fi
  fi

  if [[ "$VIBE_AUTO_WEB" -eq 1 ]]; then
    rc=0
    cmd_web || rc=$?
    vibe_record_step "web" "$rc"
    if [[ "$rc" -ne 0 && "$fail_fast" -eq 1 ]]; then
      vibe_print_summary || true
      return "$rc"
    fi
  fi

  if [[ "$VIBE_AUTO_DESKTOP" -eq 1 ]]; then
    rc=0
    cmd_desktop || rc=$?
    vibe_record_step "desktop" "$rc"
    if [[ "$rc" -ne 0 && "$fail_fast" -eq 1 ]]; then
      vibe_print_summary || true
      return "$rc"
    fi
  fi

  if [[ "$with_san" -eq 1 && "${#VIBE_AUTO_TESTS[@]}" -gt 0 ]]; then
    rc=0
    (cmd_sanitize "${VIBE_AUTO_TESTS[@]}") || rc=$?
    vibe_record_step "sanitize" "$rc"
  fi

  vibe_print_summary
}

cmd_run() {
  local label="cmd"
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --label)
        if [[ $# -lt 2 || -z "$2" ]]; then
          echo "Error: --label requires an argument" >&2
          return 1
        fi
        label="$2"; shift 2 ;;
      --) shift; break ;;
      *) break ;;
    esac
  done
  if [[ "$#" -eq 0 ]]; then
    echo "Error: run requires a command after --" >&2
    return 1
  fi
  vibe_run_quiet "$label" generic -- "$@"
}

main() {
  vibe_parse_global "$@"
  if [[ "${#VIBE_REST[@]}" -eq 0 ]]; then
    vibe_usage
    return 1
  fi
  local cmd="${VIBE_REST[0]}"
  local -a args=("${VIBE_REST[@]:1}")

  case "$cmd" in
    build) cmd_build "${args[@]}" ;;
    test|verify) cmd_test "${args[@]}" ;;
    unit) cmd_unit "${args[@]}" ;;
    sanitize|san|asan) cmd_sanitize "${args[@]}" ;;
    web) cmd_web "${args[@]}" ;;
    desktop) cmd_desktop "${args[@]}" ;;
    guard|size) cmd_guard "${args[@]}" ;;
    auto|changed) cmd_auto "${args[@]}" ;;
    run) cmd_run "${args[@]}" ;;
    list) vibe_list_targets ;;
    help|-h|--help) vibe_usage ;;
    *)
      echo "Unknown command: $cmd" >&2
      vibe_usage >&2
      return 1
      ;;
  esac
}

main "$@"
