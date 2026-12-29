#!/usr/bin/env bash
# ============================================================================
# Linux 图形界面版一键构建与打包
#   输出：dist/QtWbServerLinet-linux-x64.tar.gz
#   解压后运行 start-linux.sh 即可打开 GUI（自动探测 Wayland / X11 / Xvfb）
# 依赖：qt6-base-dev、qt6-wayland（GNOME Wayland）、cmake、g++
# ============================================================================
set -e
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

PREFIX="$ROOT/dist/QtWbServerLinet-linux-x64"
cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX"
cmake --build build-linux -j"$(nproc)"
cmake --install build-linux

# 让解压后的启动器具备可执行权限
chmod +x "$PREFIX/start-linux.sh" "$PREFIX/QtWbServerLinet" "$PREFIX/QtWbServerLinetCLI"

tar -czf "$ROOT/dist/QtWbServerLinet-linux-x64.tar.gz" \
    -C "$ROOT/dist" QtWbServerLinet-linux-x64
echo "完成：$ROOT/dist/QtWbServerLinet-linux-x64.tar.gz"
