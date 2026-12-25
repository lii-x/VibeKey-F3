#!/bin/bash
# 在 macOS 上构建 VibeKey-F3 固件（仓库内裁剪版 Firmware/sdk + ARM GCC 14.2.1）
# 用法: bash Firmware/build_fw_macos.sh [scons 参数...]
#   bash Firmware/build_fw_macos.sh            # 普通构建
#   bash Firmware/build_fw_macos.sh -c         # 清理
# 产物: Firmware/project/build_sf32lb52-vibekey_hcpu/{main.bin,bootloader/bootloader.bin,ftab/ftab.bin}
set -e

REPO_ROOT=$(cd "$(dirname "$0")/.." && pwd)
PROJECT_DIR="$REPO_ROOT/Firmware/project"
SDK_DIR="$REPO_ROOT/Firmware/sdk"

# 工具链与 SCons 默认放在 /Volumes/VibeKeyBuild（由本机 sparsebundle 挂载）。
# 可用环境变量覆盖：VIBEKEY_ARM_GCC（bin 目录）、VIBEKEY_SCONS_VENV、JOBS。
if [ ! -d /Volumes/VibeKeyBuild/toolchain/bin ]; then
  SPARSE="/Volumes/DATA/vibekey-fw/VibeKeyBuild.sparsebundle"
  if [ -d "$SPARSE" ]; then
    hdiutil attach "$SPARSE" -nobrowse >/dev/null
  fi
fi

GCC_BIN="${VIBEKEY_ARM_GCC:-/Volumes/VibeKeyBuild/toolchain/bin}"
SCONS_VENV="${VIBEKEY_SCONS_VENV:-/Volumes/VibeKeyBuild/venv}"
SCONS="$SCONS_VENV/bin/scons"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}"

if [ ! -x "$GCC_BIN/arm-none-eabi-gcc" ]; then
  echo "ERROR: 找不到 arm-none-eabi-gcc，请设置 VIBEKEY_ARM_GCC 指向工具链 bin 目录" >&2
  exit 1
fi
if [ ! -x "$SCONS" ]; then
  echo "ERROR: 找不到 scons，请设置 VIBEKEY_SCONS_VENV 指向 Python venv" >&2
  exit 1
fi

export SIFLI_SDK="$SDK_DIR"
export SIFLI_SDK_PATH="$SDK_DIR"
export RTT_CC="gcc"
export RTT_EXEC_PATH="$GCC_BIN"
export PYTHONPATH="$SDK_DIR/tools/build"
export PATH="$SCONS_VENV/bin:$GCC_BIN:/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin"

cd "$PROJECT_DIR"
exec "$SCONS" \
  --board=sf32lb52-vibekey_hcpu \
  --board_search_path="$REPO_ROOT/Firmware/boards" \
  -j"$JOBS" "$@"
