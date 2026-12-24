#!/usr/bin/env bash
# Shared helper for compiling C unit tests linked against pico-agent object files.

ROOT="${ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
BUILD_DIR="${BUILD_DIR:-$ROOT/build}"

pico_cache_val() {
  local key="$1"
  local cache="$BUILD_DIR/CMakeCache.txt"
  if [ -f "$cache" ]; then
    grep -E "^${key}:[^=]*=" "$cache" | head -n1 | cut -d= -f2-
  fi
}

CSILK_ROOT="${CSILK_ROOT:-$(pico_cache_val CSILK_ROOT)}"
CSILK_ROOT="${CSILK_ROOT:-$ROOT/../csilk}"
CSILK_BUILD_DIR="${CSILK_BUILD_DIR:-$(pico_cache_val CSILK_BUILD_DIR)}"
CSILK_BUILD_DIR="${CSILK_BUILD_DIR:-$CSILK_ROOT/build}"
CSILK_AI_ROOT="${CSILK_AI_ROOT:-$(pico_cache_val CSILK_AI_ROOT)}"
CSILK_AI_ROOT="${CSILK_AI_ROOT:-$ROOT/../csilk-ai}"
CSILK_AI_BUILD_DIR="${CSILK_AI_BUILD_DIR:-$(pico_cache_val CSILK_AI_BUILD_DIR)}"
CSILK_AI_BUILD_DIR="${CSILK_AI_BUILD_DIR:-$CSILK_AI_ROOT/build-ai}"
CMODEL_ROOT="${CMODEL_ROOT:-$(pico_cache_val CMODEL_ROOT)}"
CMODEL_ROOT="${CMODEL_ROOT:-$ROOT/../cmod}"
CMODEL_BUILD_DIR="${CMODEL_BUILD_DIR:-$(pico_cache_val CMODEL_BUILD_DIR)}"
CMODEL_BUILD_DIR="${CMODEL_BUILD_DIR:-$CMODEL_ROOT/build/lib}"

PICO_SANITIZE_FLAGS="${PICO_SANITIZE_FLAGS:-$(pico_cache_val PICO_SANITIZE_FLAGS)}"
SAN_FLAGS=""
SAN_LD_PRELOAD=""
if [[ -n "$PICO_SANITIZE_FLAGS" ]]; then
  SAN_FLAGS="-fsanitize=$PICO_SANITIZE_FLAGS -fno-omit-frame-pointer -g"
  # ASan's runtime must be the first shared object loaded. When the system has an
  # /etc/ld.so.preload entry (e.g. libeagleaudithook.so) it precedes libasan and the
  # process aborts with "ASan runtime does not come first". Preload libasan explicitly
  # so it wins the ordering regardless of ld.so.preload.
  case ",$PICO_SANITIZE_FLAGS," in
    *,address,*) SAN_LD_PRELOAD="$(gcc -print-file-name=libasan.so 2>/dev/null)" ;;
  esac
fi

C_STD_FLAG="-std=c23"
if ! gcc -std=c23 -x c -fsyntax-only /dev/null >/dev/null 2>&1; then
  C_STD_FLAG="-std=c2x"
fi

EXTRA_DB_LIBS=()
if nm -u "$CSILK_BUILD_DIR/libcsilk-db.a" 2>/dev/null | grep -q 'PQconnectdb'; then
  EXTRA_DB_LIBS+=(-lpq)
fi

pico_build_unit_test() {
  local src_file="$1"
  local out_bin="$2"
  local -a extra_inc=()
  if [ -d "$CMODEL_ROOT/build/include" ]; then
    extra_inc+=(-I"$CMODEL_ROOT/build/include")
  fi
  local -a san_arr=()
  if [[ -n "$SAN_FLAGS" ]]; then
    read -r -a san_arr <<< "$SAN_FLAGS"
  fi
  local -a objs=()
  local obj_root="$BUILD_DIR/CMakeFiles/pico-agent.dir/src"
  while IFS= read -r obj; do
    local rel="${obj#"$obj_root"/}"
    local src_c="$ROOT/src/${rel%.o}"
    if [[ "$obj" == *.c.o && ! -f "$src_c" ]]; then
      continue
    fi
    objs+=("$obj")
  done < <(find "$obj_root" -name '*.o' ! -name 'main.c.o' | sort)

  gcc "$C_STD_FLAG" -Wall -Wextra -D_GNU_SOURCE \
    "${san_arr[@]}" \
    -I"$ROOT/src" \
    -I"$CSILK_ROOT/include" \
    -I"$CSILK_BUILD_DIR/include" \
    -I"$CSILK_AI_ROOT/packages/ai/include" \
    -I"$CMODEL_ROOT/include" \
    "${extra_inc[@]}" \
    "$src_file" \
    "${objs[@]}" \
    -L"$CSILK_BUILD_DIR" \
    -L"$CSILK_AI_BUILD_DIR" \
    -L"$CMODEL_BUILD_DIR" \
    -Wl,-rpath,"$CSILK_BUILD_DIR" \
    -Wl,-rpath,"$CSILK_AI_BUILD_DIR" \
    -Wl,-rpath,"$CMODEL_BUILD_DIR" \
    -Wl,--start-group \
    "$CSILK_BUILD_DIR/libcsilk-base.a" \
    "$CSILK_BUILD_DIR/libcsilk-db.a" \
    "$CSILK_BUILD_DIR/libcsilk-http.a" \
    "$CSILK_BUILD_DIR/libcsilk-app.a" \
    "$CSILK_BUILD_DIR/libcsilk-middleware.a" \
    "$CSILK_BUILD_DIR/libcsilk-runtime.a" \
    "$CSILK_BUILD_DIR/libyyjson.a" \
    "$CSILK_AI_BUILD_DIR/libcsilk_ai.a" \
    "$CMODEL_BUILD_DIR/libcmodel.a" \
    -lssl -lcrypto -lcurl -luv -lnghttp2 -lllhttp -lyaml -lsqlite3 "${EXTRA_DB_LIBS[@]}" -lpthread -ldl -lm \
    -Wl,--end-group \
    -Wl,--allow-shlib-undefined -Wl,-E \
    -o "$out_bin"

  # When sanitizing, ASan's runtime must be the first shared object loaded. A system
  # /etc/ld.so.preload entry (e.g. libeagleaudithook.so) otherwise precedes libasan and
  # aborts with "ASan runtime does not come first". Replace the produced ELF with a thin
  # executable wrapper that preloads libasan before exec, so callers can keep invoking
  # "$BIN" directly without per-script LD_PRELOAD plumbing.
  if [[ -n "$SAN_LD_PRELOAD" && -f "$SAN_LD_PRELOAD" ]]; then
    local real_bin="${out_bin}.real"
    mv "$out_bin" "$real_bin"
    if [[ -n "${PICO_SAN_REAL_LIST:-}" ]]; then
      printf '%s\n' "$real_bin" >>"$PICO_SAN_REAL_LIST"
    fi
    cat >"$out_bin" <<WRAP
#!/usr/bin/env bash
case ":\${LD_PRELOAD:-}:" in
  *":$SAN_LD_PRELOAD:"*) exec "$real_bin" "\$@" ;;
  *) exec env LD_PRELOAD="$SAN_LD_PRELOAD\${LD_PRELOAD:+:\$LD_PRELOAD}" "$real_bin" "\$@" ;;
esac
WRAP
    chmod +x "$out_bin"
  fi
}
