#!/bin/bash
# build-lite.sh — 构建 litecore 精简版（原生 x86_64 + ARMv7 静态 musl / 动态 glibc）
# 用法: ./scripts/build-lite.sh [release|debug]
# 依赖: zig（交叉编译）；原生构建也可用 gcc
set -euo pipefail

MODE="${1:-release}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"
cd "$PROJECT_DIR"

if ! command -v zig &>/dev/null; then
  echo "错误: 需要 zig 编译器 (https://ziglang.org/download)" >&2
  exit 1
fi

SRC="src/lite/main.c src/lite/config.c"
VER="$(sed -n 's/^local GATEKEEPER_VERSION = "\(.*\)"/\1/p' xmake.lua | head -1)"
[ -n "$VER" ] || VER="dev"

if [ "$MODE" = "debug" ]; then
  OPT=(-O0 -g)
else
  OPT=(-Os -s)
fi

COMMON=(-std=c99 -Wall -Wextra -Wpedantic -ffunction-sections -fdata-sections -DGATEKEEPER_VERSION="\"$VER\"")
LD=(-Wl,--gc-sections)

OUT_NATIVE="build/lite/x86_64-linux-musl"
OUT_ARM_MUSL="build/lite/armv7-musl"
OUT_ARM_GLIBC="build/lite/armv7-glibc"
mkdir -p "$OUT_NATIVE" "$OUT_ARM_MUSL" "$OUT_ARM_GLIBC"

echo "==> 原生 x86_64 (静态 musl)"
zig cc -target x86_64-linux-musl "${COMMON[@]}" "${OPT[@]}" -static "${LD[@]}" $SRC -o "$OUT_NATIVE/gatekeeper-lite"

echo "==> ARMv7 静态 musl"
zig cc -target arm-linux-musleabihf "${COMMON[@]}" "${OPT[@]}" -static "${LD[@]}" $SRC -o "$OUT_ARM_MUSL/gatekeeper-lite"

echo "==> ARMv7 动态 glibc"
zig cc -target arm-linux-gnueabihf "${COMMON[@]}" "${OPT[@]}" "${LD[@]}" $SRC -o "$OUT_ARM_GLIBC/gatekeeper-lite"

echo ""
ls -l "$OUT_NATIVE/gatekeeper-lite" "$OUT_ARM_MUSL/gatekeeper-lite" "$OUT_ARM_GLIBC/gatekeeper-lite"
