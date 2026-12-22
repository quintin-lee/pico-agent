#!/usr/bin/env bash
# 独立打包 pico-agent Tauri 桌面端。
# 用法：
#   ./scripts/build-desktop.sh                          # 自动使用 Tauri CLI 打包当前平台安装包
#   ./scripts/build-desktop.sh --bundles deb,appimage   # 指定打包格式
#   ./scripts/build-desktop.sh --api-base https://...   # 固定默认后端地址
#   ./scripts/build-desktop.sh --binary-only            # 仅编译内嵌前端的 Release 单文件二进制
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WEB_DIR="$ROOT/web"
TAURI_DIR="$ROOT/desktop/src-tauri"

BUNDLES=""
BINARY_ONLY=0
API_BASE="${VITE_API_BASE_URL:-}"

usage() {
  cat <<'EOF'
用法: ./scripts/build-desktop.sh [选项]

选项:
  --bundles <list>   传给 tauri build --bundles（如 deb,appimage,rpm,dmg,msi,nsis,all）
  --api-base <url>   编译期默认后端地址（等价于设置 VITE_API_BASE_URL）
  --binary-only      跳过安装包制作，仅编译 Release 可执行文件
  -h, --help         显示帮助信息
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --bundles)
      if [[ $# -lt 2 || -z "$2" ]]; then
        echo "错误: --bundles 需要一个参数" >&2
        exit 1
      fi
      BUNDLES="$2"
      shift 2
      ;;
    --api-base)
      if [[ $# -lt 2 || -z "$2" ]]; then
        echo "错误: --api-base 需要一个参数" >&2
        exit 1
      fi
      API_BASE="$2"
      shift 2
      ;;
    --binary-only)
      BINARY_ONLY=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "未知参数: $1" >&2
      usage >&2
      exit 1
      ;;
  esac
done

if [[ -n "$API_BASE" ]]; then
  export VITE_API_BASE_URL="$API_BASE"
fi

if [[ ! -d "$WEB_DIR/node_modules" ]]; then
  echo "未检测到 web/node_modules，正在安装前端依赖..."
  if [[ -f "$WEB_DIR/package-lock.json" ]]; then
    npm --prefix "$WEB_DIR" ci
  else
    npm --prefix "$WEB_DIR" install
  fi
fi

if [[ "$BINARY_ONLY" -eq 1 ]]; then
  echo "构建前端静态资源..."
  npm --prefix "$WEB_DIR" run build
  echo "编译桌面端 Release 二进制..."
  cargo build --release --manifest-path "$TAURI_DIR/Cargo.toml"
  echo "构建完成: $TAURI_DIR/target/release/pico-agent-desktop"
  exit 0
fi

TAURI_CMD=()
if cargo tauri --version >/dev/null 2>&1; then
  TAURI_CMD=(cargo tauri)
elif [[ -x "$WEB_DIR/node_modules/.bin/tauri" ]]; then
  TAURI_CMD=("$WEB_DIR/node_modules/.bin/tauri")
elif command -v tauri >/dev/null 2>&1; then
  TAURI_CMD=(tauri)
else
  cat >&2 <<'EOF'
错误: 未检测到 Tauri v2 CLI。
请先任选其一安装：
  1. cargo install tauri-cli --version "^2"
  2. npm --prefix web install -D @tauri-apps/cli

或仅编译单文件可执行程序（无需安装包）：
  ./scripts/build-desktop.sh --binary-only
EOF
  exit 1
fi

BUILD_ARGS=(build)
if [[ -n "$BUNDLES" ]]; then
  BUILD_ARGS+=(--bundles "$BUNDLES")
fi

echo "使用 ${TAURI_CMD[*]} ${BUILD_ARGS[*]} 打包桌面端..."
(
  cd "$TAURI_DIR"
  "${TAURI_CMD[@]}" "${BUILD_ARGS[@]}"
)

echo "打包完成，产物目录: $TAURI_DIR/target/release/bundle/"
