#!/usr/bin/env bash
# 构建 pico-agent。依赖路径可通过环境变量覆盖：
#   CSILK_ROOT / CSILK_BUILD_DIR / CSILK_AI_ROOT / CSILK_AI_BUILD_DIR / CMODEL_ROOT / CMODEL_BUILD_DIR
# 内存安全检查：PICO_SANITIZE=ON（或自定义 flags 列表）启用 ASan + UBSan，默认 OFF。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build}"

cmake -S "$ROOT" -B "$BUILD_DIR" -DPICO_SANITIZE="${PICO_SANITIZE:-OFF}"
cmake --build "$BUILD_DIR" -j"$(nproc)"
echo "构建完成: $BUILD_DIR/pico-agent"
