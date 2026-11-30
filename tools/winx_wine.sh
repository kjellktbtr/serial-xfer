#!/bin/bash
# Copyright (C) 2026 Kjell Kristian Grane Torgersen
# SPDX-License-Identifier: GPL-2.0-only
#
# Run WINX.EXE under Wine on a private X display, for quick UI checks.
#
# This is a *display* bench only.  Wine does not emulate a 16550: this agent
# talks to the UART with raw `in`/`out` instructions (see inport()/outport() in
# winx.c), and under Wine those read and write the host's real I/O ports, so
# COM1 traffic does not survive.  Use tools/winx_bench.py (QEMU) when the
# protocol matters; use this when you only need to see the window.
#
# Usage:
#   tools/winx_wine.sh                 # start, screenshot, stop
#   tools/winx_wine.sh --keep 20       # keep it up for 20 s first
#   tools/winx_wine.sh --shot out.png
#
# Requirements: wine, Xvfb, ImageMagick's `import`.

set -u

EXE_DIR=$(cd "$(dirname "$0")/.." && pwd)
HOME_DIR=${WINX_WINE_HOME:-/tmp/winx-wine}
PREFIX=$HOME_DIR/prefix
DISPLAY_NUM=${WINX_WINE_DISPLAY:-:99}
SHOT=$HOME_DIR/shot.png
KEEP=8

while [ $# -gt 0 ]; do
    case $1 in
    --keep)  KEEP=$2; shift 2 ;;
    --shot)  SHOT=$2; shift 2 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

mkdir -p "$HOME_DIR"
cp -f "$EXE_DIR/WINX.EXE" "$HOME_DIR/WINX.EXE" || exit 1

# A private prefix: never touch the user's ~/.wine (or its com1 -> /dev/ttyS0).
export WINEPREFIX=$PREFIX
export WINEDEBUG=-all

if ! xdpyinfo -display "$DISPLAY_NUM" >/dev/null 2>&1; then
    Xvfb "$DISPLAY_NUM" -screen 0 1024x768x24 >"$HOME_DIR/xvfb.log" 2>&1 &
    for _ in $(seq 20); do
        xdpyinfo -display "$DISPLAY_NUM" >/dev/null 2>&1 && break
        sleep 0.2
    done
fi
export DISPLAY=$DISPLAY_NUM

if [ ! -d "$PREFIX" ]; then
    echo "creating Wine prefix in $PREFIX (one time)…"
    wineboot -i >/dev/null 2>&1
    wineserver -w
fi

cd "$HOME_DIR" || exit 1
wine WINX.EXE >wine.log 2>&1 &
WPID=$!
sleep "$KEEP"

if ! kill -0 "$WPID" 2>/dev/null; then
    echo "WINX.EXE exited early:" >&2
    grep -viE 'MESA|DRI3|pci id' wine.log | tail -20 >&2
    exit 1
fi

if import -window root "$SHOT" 2>/dev/null; then
    echo "screenshot: $SHOT"
else
    echo "screenshot failed (is ImageMagick's import installed?)" >&2
fi

# The agent rewrites WINX.DAT every second with exactly the text it draws: on a
# machine with no monitor that is how the host reads it, and here it is the
# oracle for "is the window showing what the model says".
if [ -f WINX.DAT ]; then
    echo "--- WINX.DAT (what the window is asked to draw) ---"
    tr -d '\r' < WINX.DAT
fi

wineserver -k 2>/dev/null
wait 2>/dev/null
exit 0
