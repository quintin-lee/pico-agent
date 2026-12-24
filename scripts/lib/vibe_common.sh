#!/usr/bin/env bash
# Shared quiet-execution, log-pruning, warning/failure extraction, and CMake helpers for scripts/vibe.sh.
# Intended to be sourced by scripts/vibe.sh (expects ROOT and BUILD_DIR to be set).

VIBE_LOG_DIR="${PICO_VIBE_LOG_DIR:-/tmp/pico-vibe-logs}"
VIBE_MAX_LINES="${PICO_VIBE_MAX_LINES:-60}"
VIBE_STRICT="${PICO_VIBE_STRICT:-0}"
VIBE_VERBOSE="${PICO_VERBOSE:-${PICO_VIBE_VERBOSE:-0}}"
VIBE_KEEP_LOGS=60
VIBE_WARN_CAP=25

vibe_now_ms() {
  local ts
  ts="$(date +%s%3N 2>/dev/null || true)"
  if [[ -z "$ts" || "$ts" == *N* ]]; then
    ts="$(date +%s)000"
  fi
  printf '%s\n' "$ts"
}

vibe_fmt_dur_ms() {
  local ms="$1"
  if [[ "$ms" -lt 0 ]]; then
    ms=0
  fi
  local sec=$((ms / 1000))
  local tenths=$(((ms % 1000) / 100))
  printf '%d.%ds\n' "$sec" "$tenths"
}

vibe_sanitize_slug() {
  local raw="$1"
  printf '%s' "$raw" | tr -cs 'A-Za-z0-9._-' '-' | sed -E 's/^-+//; s/-+$//'
}

vibe_prepare_log() {
  local slug
  slug="$(vibe_sanitize_slug "$1")"
  if [[ -z "$slug" ]]; then
    slug="cmd"
  fi
  mkdir -p "$VIBE_LOG_DIR"

  # Prune oldest .log files beyond VIBE_KEEP_LOGS safely.
  local -a logs=()
  local f
  while IFS= read -r f; do
    [[ -n "$f" ]] && logs+=("$f")
  done < <(ls -1t "$VIBE_LOG_DIR"/*.log 2>/dev/null || true)

  local total="${#logs[@]}"
  if [[ "$total" -ge "$VIBE_KEEP_LOGS" ]]; then
    local i
    for ((i = VIBE_KEEP_LOGS - 1; i < total; i++)); do
      rm -f "${logs[$i]}"
    done
  fi

  local ts
  ts="$(date +%Y%m%d-%H%M%S 2>/dev/null || echo 0)"
  printf '%s/%s-%s-%s.log\n' "$VIBE_LOG_DIR" "$ts" "$$" "$slug"
}

vibe_strip_ansi() {
  # Strip CSI/OSC ANSI escape sequences and carriage returns.
  sed -E -e $'s/\x1b\\[[0-9;?]*[ -/]*[@-~]//g' \
         -e $'s/\x1b\\][^\x07\x1b]*(\x07|\x1b\\\\)//g' \
         -e 's/\r$//'
}

vibe_extract_c_warnings() {
  local log_file="$1"
  vibe_strip_ansi <"$log_file" \
    | grep -E ':[0-9]+:[0-9]+: warning:|^cc1: warning:|warning:.*\[-W' \
    | awk '!seen[$0]++' \
    || true
}

vibe_extract_rust_warnings() {
  local log_file="$1"
  vibe_strip_ansi <"$log_file" \
    | grep -E '^warning(\[[^]]+\])?:' \
    | grep -Ev '^warning: `[^`]+` .*generated [0-9]+ warning|^warning: build failed' \
    | awk '!seen[$0]++' \
    || true
}

vibe_indent_lines() {
  sed 's/^/  /'
}

vibe_extract_failure() {
  local kind="$1"
  local log_file="$2"
  local max_lines="$3"
  local tmp_clean=""
  tmp_clean="$(mktemp)"
  vibe_strip_ansi <"$log_file" >"$tmp_clean"

  local matched=""
  case "$kind" in
    c_build)
      matched="$(grep -nE -C 1 'error:|fatal error:|undefined reference|multiple definition|CMake Error|ld returned|collect2:|cannot find -l' "$tmp_clean" 2>/dev/null || true)"
      if [[ -n "$matched" ]]; then
        printf '%s\n' "$matched" | head -n "$max_lines"
      else
        tail -n "$max_lines" "$tmp_clean"
      fi
      ;;
    test)
      local diag_lines=""
      local tail_lines=""
      diag_lines="$(grep -nE -C 2 'AddressSanitizer|LeakSanitizer|UndefinedBehaviorSanitizer|SUMMARY:|Assertion|ASSERT|FAILED|FAIL:|Traceback|AssertionError|Segmentation fault|ERROR:|error:|panic' "$tmp_clean" 2>/dev/null || true)"
      tail_lines="$(tail -n 20 "$tmp_clean" 2>/dev/null || true)"
      if [[ -n "$diag_lines" ]]; then
        local diag_cap=$((max_lines - 21))
        if [[ "$diag_cap" -lt 15 ]]; then
          diag_cap="$max_lines"
        fi
        printf '%s\n' "$diag_lines" | head -n "$diag_cap"
        if [[ -n "$tail_lines" ]]; then
          printf '%s\n' "--- tail ---"
          printf '%s\n' "$tail_lines"
        fi
      else
        tail -n "$max_lines" "$tmp_clean"
      fi
      ;;
    web)
      matched="$(grep -nE -C 1 'error TS[0-9]+|ERROR|SyntaxError|RollupError|Build failed|Cannot find' "$tmp_clean" 2>/dev/null || true)"
      if [[ -n "$matched" ]]; then
        printf '%s\n' "$matched" | head -n "$max_lines"
      else
        tail -n "$max_lines" "$tmp_clean"
      fi
      ;;
    rust)
      matched="$(grep -nE '^error(\[E[0-9]+\])?:|^  -->|^[[:space:]]*\|' "$tmp_clean" 2>/dev/null || true)"
      if [[ -n "$matched" ]]; then
        printf '%s\n' "$matched" | head -n "$max_lines"
      else
        tail -n "$max_lines" "$tmp_clean"
      fi
      ;;
    *)
      tail -n "$max_lines" "$tmp_clean"
      ;;
  esac

  rm -f "$tmp_clean"
}

vibe_run_quiet() {
  local label="$1"
  local kind="$2"
  shift 2
  if [[ "${1:-}" == "--" ]]; then
    shift
  fi

  local log
  log="$(vibe_prepare_log "$label")"
  local t0 t1 dur rc
  t0="$(vibe_now_ms)"
  set +e
  "$@" >"$log" 2>&1
  rc=$?
  set -e
  t1="$(vibe_now_ms)"
  dur="$(vibe_fmt_dur_ms "$((t1 - t0))")"

  if [[ "$VIBE_VERBOSE" -eq 1 && -s "$log" ]]; then
    cat "$log"
  fi

  if [[ "$rc" -eq 0 ]]; then
    if [[ "$kind" == "c_build" || "$kind" == "rust" ]]; then
      local warns=""
      if [[ "$kind" == "c_build" ]]; then
        warns="$(vibe_extract_c_warnings "$log")"
      else
        warns="$(vibe_extract_rust_warnings "$log")"
      fi
      local wcount=0
      if [[ -n "$warns" ]]; then
        wcount="$(printf '%s\n' "$warns" | wc -l | tr -d ' ')"
      fi
      if [[ "$wcount" -eq 0 ]]; then
        printf 'PASS %s (%s, 0 warnings)\n' "$label" "$dur"
        return 0
      fi
      if [[ "$VIBE_STRICT" -eq 1 ]]; then
        printf 'FAIL %s (strict: %d warnings, %s) log=%s\n' "$label" "$wcount" "$dur" "$log"
        printf '%s\n' "$warns" | head -n "$VIBE_WARN_CAP" | vibe_indent_lines
        if [[ "$wcount" -gt "$VIBE_WARN_CAP" ]]; then
          printf '  ... (%d more warnings in log)\n' "$((wcount - VIBE_WARN_CAP))"
        fi
        return 1
      fi
      printf 'WARN %s (%s, %d warnings) log=%s\n' "$label" "$dur" "$wcount" "$log"
      printf '%s\n' "$warns" | head -n "$VIBE_WARN_CAP" | vibe_indent_lines
      if [[ "$wcount" -gt "$VIBE_WARN_CAP" ]]; then
        printf '  ... (%d more warnings in log)\n' "$((wcount - VIBE_WARN_CAP))"
      fi
      return 0
    fi
    printf 'PASS %s (%s)\n' "$label" "$dur"
    return 0
  fi

  printf 'FAIL %s (exit=%d, %s) log=%s\n' "$label" "$rc" "$dur" "$log"
  local snippet=""
  snippet="$(vibe_extract_failure "$kind" "$log" "$VIBE_MAX_LINES" | head -n "$VIBE_MAX_LINES" || true)"
  if [[ -n "$snippet" ]]; then
    printf '%s\n' "$snippet" | vibe_indent_lines
  fi
  return "$rc"
}

vibe_cache_sanitize_flags() {
  local build_dir="$1"
  local cache="$build_dir/CMakeCache.txt"
  if [[ ! -f "$cache" ]]; then
    printf ''
    return 0
  fi
  local val
  val="$(grep -E '^PICO_SANITIZE_FLAGS:[^=]*=' "$cache" | head -n1 | cut -d= -f2- || true)"
  printf '%s' "$val"
}

vibe_resolve_sanitize_flags() {
  local req="${1:-OFF}"
  local upper
  upper="$(printf '%s' "$req" | tr '[:lower:]' '[:upper:]')"
  case "$upper" in
    ""|"OFF") printf '' ;;
    "ON") printf 'address,undefined' ;;
    *) printf '%s' "$req" ;;
  esac
}

vibe_cmake_build_impl() {
  local sanitize_req="$1"
  local need_cfg="$2"
  local jobs
  jobs="$(nproc 2>/dev/null || echo 4)"
  if [[ -f "$BUILD_DIR/pico-agent.real" ]]; then
    mv -f "$BUILD_DIR/pico-agent.real" "$BUILD_DIR/pico-agent"
  fi
  if [[ "$need_cfg" -eq 1 ]]; then
    cmake -S "$ROOT" -B "$BUILD_DIR" -DPICO_SANITIZE="$sanitize_req"
  fi
  cmake --build "$BUILD_DIR" -j"$jobs"
}

vibe_cmake_build() {
  local sanitize_req="${1:-OFF}"
  local force_cfg="${2:-0}"
  local label="${3:-build}"
  local want_flags cur_flags need_cfg=0

  want_flags="$(vibe_resolve_sanitize_flags "$sanitize_req")"
  if [[ ! -f "$BUILD_DIR/CMakeCache.txt" || "$force_cfg" -eq 1 ]]; then
    need_cfg=1
  else
    cur_flags="$(vibe_cache_sanitize_flags "$BUILD_DIR")"
    if [[ "$cur_flags" != "$want_flags" ]]; then
      need_cfg=1
    fi
  fi

  vibe_run_quiet "$label" c_build -- vibe_cmake_build_impl "$sanitize_req" "$need_cfg"
}
