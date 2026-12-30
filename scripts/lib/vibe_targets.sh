#!/usr/bin/env bash
# Target resolution, presets, change-aware target detection, and file-size guard for scripts/vibe.sh.
# Intended to be sourced by scripts/vibe.sh (expects ROOT to be set).

VIBE_RESOLVED_TARGETS=()
VIBE_AUTO_BUILD=0
VIBE_AUTO_TESTS=()
VIBE_AUTO_WEB=0
VIBE_AUTO_DESKTOP=0
VIBE_AUTO_FILES=()

vibe_array_contains() {
  local needle="$1"
  shift
  local item
  for item in "$@"; do
    if [[ "$item" == "$needle" ]]; then
      return 0
    fi
  done
  return 1
}

vibe_resolve_verify_target() {
  local raw="$1"
  local name="$raw"
  name="${name#tests/e2e/}"
  name="${name#./tests/e2e/}"
  name="${name#verify_}"
  name="${name%.sh}"

  case "$name" in
    core) name="coding_core" ;;
    fast) name="fast_tools" ;;
    parity) name="codex_parity" ;;
    app) name="app_server" ;;
  esac

  if [[ ! -f "$ROOT/tests/e2e/verify_${name}.sh" ]]; then
    printf 'Unknown verify target: %s (expected tests/e2e/verify_%s.sh)\n' "$raw" "$name" >&2
    return 1
  fi
  printf '%s\n' "$name"
}

vibe_expand_verify_targets() {
  VIBE_RESOLVED_TARGETS=()
  local -a expanded=()
  local arg f base resolved
  for arg in "$@"; do
    case "$arg" in
      smoke|quick)
        expanded+=(compact fast_tools subagent codex_parity)
        ;;
      main)
        expanded+=(coding_core compact fast_tools codex_parity app_server thread_host thread_host_repo thread_host_ext tui runner)
        ;;
      all)
        for f in "$ROOT"/tests/e2e/verify_*.sh; do
          [[ -f "$f" ]] || continue
          base="$(basename "$f")"
          base="${base#verify_}"
          base="${base%.sh}"
          expanded+=("$base")
        done
        ;;
      *)
        resolved="$(vibe_resolve_verify_target "$arg")" || return 1
        expanded+=("$resolved")
        ;;
    esac
  done

  # Deduplicate preserving order; skip subagent if coding_core is already included (it invokes verify_subagent.sh).
  local has_coding_core=0
  local item
  for item in "${expanded[@]}"; do
    if [[ "$item" == "coding_core" ]]; then
      has_coding_core=1
      break
    fi
  done

  local -a deduped=()
  for item in "${expanded[@]}"; do
    if [[ "$has_coding_core" -eq 1 && "$item" == "subagent" ]]; then
      continue
    fi
    if [[ "${#deduped[@]}" -eq 0 ]] || ! vibe_array_contains "$item" "${deduped[@]}"; then
      deduped+=("$item")
    fi
  done

  VIBE_RESOLVED_TARGETS=("${deduped[@]}")
}

vibe_resolve_unit_target() {
  local raw="$1"
  local name="$raw"
  name="${name#tests/unit/}"
  name="${name#./tests/unit/}"
  name="${name#test_}"
  name="${name%.c}"

  case "$name" in
    tui) name="cli_vibe" ;;
    runner) name="runner_broker" ;;
    core) name="coding_core" ;;
    fast) name="fast_tools" ;;
    parity) name="codex_parity" ;;
  esac

  if [[ ! -f "$ROOT/tests/unit/test_${name}.c" ]]; then
    printf 'Unknown unit test target: %s (expected tests/unit/test_%s.c)\n' "$raw" "$name" >&2
    return 1
  fi
  printf '%s\n' "$name"
}

vibe_list_targets() {
  local -a verifies=()
  local -a units=()
  local f base
  for f in "$ROOT"/tests/e2e/verify_*.sh; do
    [[ -f "$f" ]] || continue
    base="$(basename "$f")"
    base="${base#verify_}"
    base="${base%.sh}"
    verifies+=("$base")
  done
  for f in "$ROOT"/tests/unit/test_*.c; do
    [[ -f "$f" ]] || continue
    base="$(basename "$f")"
    base="${base#test_}"
    base="${base%.c}"
    units+=("$base")
  done
  printf 'presets: smoke (compact fast_tools subagent codex_parity) | main | all\n'
  printf 'verify:  %s\n' "${verifies[*]}"
  printf 'unit:    %s\n' "${units[*]}"
  printf 'aliases: core->coding_core fast->fast_tools parity->codex_parity app->app_server (unit: tui->cli_vibe runner->runner_broker)\n'
}

vibe_collect_changed_files() {
  local base_ref="${1:-}"
  local -a raw_files=()
  local line path

  if [[ -n "$base_ref" ]]; then
    while IFS= read -r path; do
      [[ -n "$path" ]] && raw_files+=("$path")
    done < <(git -C "$ROOT" diff --name-only "${base_ref}...HEAD" 2>/dev/null || true)
  fi

  while IFS= read -r line; do
    [[ -z "$line" ]] && continue
    path="${line:3}"
    if [[ "$path" == *" -> "* ]]; then
      path="${path##* -> }"
    fi
    path="${path#\"}"
    path="${path%\"}"
    [[ -n "$path" ]] && raw_files+=("$path")
  done < <(git -C "$ROOT" status --porcelain 2>/dev/null || true)

  local -a deduped=()
  for path in "${raw_files[@]}"; do
    if [[ "${#deduped[@]}" -eq 0 ]] || ! vibe_array_contains "$path" "${deduped[@]}"; then
      deduped+=("$path")
    fi
  done
  VIBE_AUTO_FILES=("${deduped[@]}")
}

vibe_add_auto_test() {
  local t="$1"
  if [[ -f "$ROOT/tests/e2e/verify_${t}.sh" ]]; then
    if [[ "${#VIBE_AUTO_TESTS[@]}" -eq 0 ]] || ! vibe_array_contains "$t" "${VIBE_AUTO_TESTS[@]}"; then
      VIBE_AUTO_TESTS+=("$t")
    fi
  fi
}

vibe_detect_changed_targets() {
  local base_ref="${1:-}"
  VIBE_AUTO_BUILD=0
  VIBE_AUTO_TESTS=()
  VIBE_AUTO_WEB=0
  VIBE_AUTO_DESKTOP=0
  VIBE_AUTO_FILES=()

  vibe_collect_changed_files "$base_ref"

  local f ubase
  for f in "${VIBE_AUTO_FILES[@]}"; do
    case "$f" in
      src/services/ai/coding/compact/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test compact ;;
      src/services/ai/coding/subagent/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test subagent; vibe_add_auto_test codex_multiagent ;;
      src/services/ai/coding/lsp/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test lsp; vibe_add_auto_test coding_core ;;
      src/services/ai/coding/tools/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test fast_tools; vibe_add_auto_test coding_core ;;
      src/services/ai/coding/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test coding_core; vibe_add_auto_test codex_parity ;;
      src/services/ai/runtime/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test compact; vibe_add_auto_test coding_core ;;
      src/services/ai/model/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test codex_model_wire; vibe_add_auto_test coding_core ;;
      src/services/ai/policy/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test coding_core; vibe_add_auto_test codex_requirements ;;
      src/services/ai/runner/*|src/cli/runner/*|src/interfaces/http/controllers/*runner*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test runner ;;
      src/cli/tui/coding_tui_callbacks*|src/cli/tui/coding_tui_priv.h)
        # Callback consumers must keep the state_lock contract: run the
        # dedicated gate plus the full security audit (its check 4 delegates
        # to the same gate) so `vibe.sh auto` covers both entry points.
        VIBE_AUTO_BUILD=1
        vibe_add_auto_test callback_thread_safety
        vibe_add_auto_test security_audit ;;
      src/cli/tui/*|src/cli/exec/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test tui ;;
      src/cli/config/*|src/cli/session/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test tui; vibe_add_auto_test codex_requirements ;;
      src/cli/app_server/host/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test thread_host; vibe_add_auto_test app_server ;;
      src/cli/app_server/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test app_server; vibe_add_auto_test codex_app_v2 ;;
      src/infrastructure/config/secret.c|src/interfaces/http/server_bootstrap.c)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test security_audit ;;
      src/interfaces/http/middlewares/*|src/interfaces/http/controllers/auth_controller.c)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test http_boundary ;;
      src/common/schedule_cron.c|src/common/worker_pool.c|src/application/automation/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test cloud_automations ;;
      src/common/http_safety*.c)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test http_safety_units ;;
      src/infrastructure/config/secret.c)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test security_core ;;
      src/services/ai/coding/sandbox/coding_sandbox_exec_rules*.c)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test codex_requirements ;;
      src/*|CMakeLists.txt|cmake/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test coding_core ;;
      tests/unit/test_cli_vibe.c|tests/e2e/verify_tui_e2e.py)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test tui ;;
      tests/unit/test_worker_pool_units.c|tests/unit/test_schedule_cron_units.c)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test cloud_automations ;;
      tests/unit/test_exec_rules_parse_units.c)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test codex_requirements ;;
      tests/unit/test_runner_broker.c)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test runner ;;
      tests/unit/test_*.c)
        VIBE_AUTO_BUILD=1
        ubase="$(basename "$f")"
        ubase="${ubase#test_}"
        ubase="${ubase%.c}"
        vibe_add_auto_test "$ubase"
        ;;
      tests/e2e/verify_*.sh)
        VIBE_AUTO_BUILD=1
        ubase="$(basename "$f")"
        ubase="${ubase#verify_}"
        ubase="${ubase%.sh}"
        vibe_add_auto_test "$ubase"
        ;;
      tests/common/*)
        VIBE_AUTO_BUILD=1; vibe_add_auto_test compact ;;
      web/*)
        VIBE_AUTO_WEB=1 ;;
      desktop/src-tauri/*)
        VIBE_AUTO_DESKTOP=1 ;;
    esac
  done

  if [[ "${#VIBE_AUTO_TESTS[@]}" -gt 0 ]]; then
    local -a filtered=()
    local has_core=0
    local t
    for t in "${VIBE_AUTO_TESTS[@]}"; do
      [[ "$t" == "coding_core" ]] && has_core=1
    done
    for t in "${VIBE_AUTO_TESTS[@]}"; do
      if [[ "$has_core" -eq 1 && "$t" == "subagent" ]]; then
        continue
      fi
      filtered+=("$t")
    done
    VIBE_AUTO_TESTS=("${filtered[@]}")
  fi
}

vibe_check_guard() {
  local mode_all="$1"
  local strict="$2"
  shift 2
  local -a files=()
  local f

  if [[ "$mode_all" -eq 1 ]]; then
    while IFS= read -r f; do
      [[ -n "$f" ]] && files+=("$f")
    done < <(find "$ROOT/src" -name '*.c' 2>/dev/null | sed "s|^$ROOT/||" | sort)
    if [[ -d "$ROOT/web/src" ]]; then
      while IFS= read -r f; do
        [[ -n "$f" ]] && files+=("$f")
      done < <(find "$ROOT/web/src" \( -name '*.ts' -o -name '*.tsx' \) 2>/dev/null | sed "s|^$ROOT/||" | sort)
    fi
    if [[ -d "$ROOT/desktop/src-tauri/src" ]]; then
      while IFS= read -r f; do
        [[ -n "$f" ]] && files+=("$f")
      done < <(find "$ROOT/desktop/src-tauri/src" -name '*.rs' 2>/dev/null | sed "s|^$ROOT/||" | sort)
    fi
  elif [[ "$#" -gt 0 ]]; then
    files=("$@")
  else
    vibe_collect_changed_files ""
    if [[ "${#VIBE_AUTO_FILES[@]}" -gt 0 ]]; then
      files=("${VIBE_AUTO_FILES[@]}")
    else
      # No changed files to scan: report SKIP instead of a misleading empty PASS.
      printf 'SKIP guard (no changed files to check; use --all for a full scan)\n'
      return 0
    fi
  fi

  local checked=0 warns=0 viols=0
  local -a findings=()
  local full lines soft hard

  for f in "${files[@]}"; do
    full="$ROOT/$f"
    [[ -f "$full" ]] || continue
    case "$f" in
      src/*.c)
        soft=300; hard=500 ;;
      web/src/*.ts|web/src/*.tsx)
        soft=250; hard=400 ;;
      desktop/src-tauri/src/*.rs)
        soft=300; hard=500 ;;
      *)
        continue ;;
    esac
    checked=$((checked + 1))
    lines="$(wc -l <"$full" | tr -d ' ')"
    if [[ "$lines" -gt "$hard" ]]; then
      viols=$((viols + 1))
      findings+=("  VIOLATION $f ($lines lines > $hard)")
    elif [[ "$lines" -gt "$soft" ]]; then
      warns=$((warns + 1))
      findings+=("  WARN      $f ($lines lines > $soft)")
    fi
  done

  if [[ "$viols" -eq 0 && "$warns" -eq 0 ]]; then
    printf 'PASS guard (%d files checked, 0 warnings, 0 violations)\n' "$checked"
    return 0
  fi

  if [[ "$viols" -gt 0 || ( "$strict" -eq 1 && "$warns" -gt 0 ) ]]; then
    printf 'FAIL guard (%d files checked, %d warnings, %d violations)\n' "$checked" "$warns" "$viols"
    printf '%s\n' "${findings[@]}"
    return 1
  fi

  printf 'WARN guard (%d files checked, %d warnings, 0 violations)\n' "$checked" "$warns"
  printf '%s\n' "${findings[@]}"
  return 0
}
