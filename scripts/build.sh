#!/usr/bin/env bash
# Build pico-agent. Dependency paths can be overridden via environment variables:
#   CSILK_ROOT / CSILK_BUILD_DIR / CSILK_AI_ROOT / CSILK_AI_BUILD_DIR / CMODEL_ROOT / CMODEL_BUILD_DIR
# Memory safety check: PICO_SANITIZE=ON (or a custom flags list) enables ASan + UBSan, default OFF.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build}"

cmake -S "$ROOT" -B "$BUILD_DIR" -DPICO_SANITIZE="${PICO_SANITIZE:-OFF}"
cmake --build "$BUILD_DIR" -j"$(nproc)"
echo "Build complete: $BUILD_DIR/pico-agent"
