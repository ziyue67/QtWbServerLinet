#!/usr/bin/env bash
# ============================================================================
# QtWbServerLinet Linux 图形界面启动器
#   直接运行：./start-linux.sh              -> 启动 GUI 窗口
#   命令行版：./start-linux.sh --cli <参数> -> 转发给 QtWbServerLinetCLI
# 自动探测 Wayland / X11；没有桌面时尝试 Xvfb，仍不可用则给出明确提示。
# ============================================================================
set -e
DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ "${1:-}" = "--cli" ]; then
    shift
    if [ ! -x "$DIR/QtWbServerLinetCLI" ]; then
        echo "未找到 QtWbServerLinetCLI，请先执行 cmake --build 构建" >&2
        exit 1
    fi
    exec "$DIR/QtWbServerLinetCLI" "$@"
fi

if [ ! -x "$DIR/QtWbServerLinet" ]; then
    echo "未找到 QtWbServerLinet，请先执行 cmake --build 构建" >&2
    exit 1
fi

UID_NUM="$(id -u)"
[ -n "${XDG_RUNTIME_DIR:-}" ] || [ ! -d "/run/user/$UID_NUM" ] || export XDG_RUNTIME_DIR="/run/user/$UID_NUM"

# 已经处于图形会话中，直接启动
if [ -n "${WAYLAND_DISPLAY:-}" ] || [ -n "${DISPLAY:-}" ]; then
    exec "$DIR/QtWbServerLinet" "$@"
fi

# 从桌面会话里补 WAYLAND_DISPLAY
if [ -n "${XDG_RUNTIME_DIR:-}" ]; then
    for sock in "$XDG_RUNTIME_DIR"/wayland-*; do
        if [ -S "$sock" ]; then
            export WAYLAND_DISPLAY="$(basename "$sock")"
            exec "$DIR/QtWbServerLinet" "$@"
        fi
    done
fi

# 回退到 X11 socket
for sock in /tmp/.X11-unix/X*; do
    if [ -S "$sock" ]; then
        export DISPLAY=":${sock##*/X}"
        exec "$DIR/QtWbServerLinet" "$@"
    fi
done

# 无桌面环境时用虚拟显示运行（仍会打开 Qt 窗口，可用 VNC / Xvfb 查看）
if command -v xvfb-run >/dev/null 2>&1; then
    echo "未检测到图形桌面，使用 Xvfb 虚拟显示启动 GUI" >&2
    exec xvfb-run -a "$DIR/QtWbServerLinet" "$@"
fi

echo "未检测到图形桌面，且系统没有 xvfb-run，无法启动 GUI。" >&2
echo "请使用 --cli 参数运行命令行版，或先安装 qt6-wayland / xvfb。" >&2
exit 1
