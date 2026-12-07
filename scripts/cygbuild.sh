#!/usr/bin/env bash
# cygbuild.sh —— 在 Windows 上用便携版 Cygwin 编译本项目（仅用于本地验证）
#
# 用法：
#   bash scripts/cygbuild.sh            # 构建全部
#   bash scripts/cygbuild.sh unit       # 构建并运行单元测试
#   bash scripts/cygbuild.sh e2e        # 构建并运行端到端测试
#
# 说明：课程要求的目标平台是 Linux（gcc/glibc）。本脚本只是为了让项目在
# 没有 Linux 环境的机器上也能编译验证，因此通过 PATH 前置 Cygwin 的工具链，
# 并关闭 MSYS 的路径自动转换。
set -euo pipefail

CYGWIN_BIN="${CYGWIN_BIN:-$HOME/.workbuddy/binaries/cygwin/bin}"
if [ ! -x "$CYGWIN_BIN/gcc.exe" ] && [ ! -x "$CYGWIN_BIN/gcc" ]; then
    echo "未找到 Cygwin gcc：$CYGWIN_BIN" >&2
    echo "请用 CYGWIN_BIN=/path/to/cygwin/bin 指定，或在 Linux 上直接 make" >&2
    exit 1
fi

export PATH="$CYGWIN_BIN:$PATH"
export MSYS_NO_PATHCONV=1
export MSYS2_ARG_CONV_EXCL='*'

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

TARGET="${1:-all}"
make "$TARGET" CC=gcc
