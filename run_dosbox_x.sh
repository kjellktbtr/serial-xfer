#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Run XC.COM (the C agent) under DOSBox-X with COM1 on a TCP nullmodem, so
# host.py --tcp 127.0.0.1:4556 can drive it headlessly.
#
#   ./run_dosbox_x.sh [workdir] [port]
# Defaults: workdir = a temp dir holding XC.COM and XFER.COM, port = 4556
#
# Then, from another shell:
#   python3 host.py --tcp 127.0.0.1:4556 info
#   python3 host.py --tcp 127.0.0.1:4556 exec "DIR"
#   python3 host.py --tcp 127.0.0.1:4556 screen shot.png
#   python3 host.py --tcp 127.0.0.1:4556 quit
#
# Set HEADLESS=1 (default when no DISPLAY) to run without a window.
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="${1:-}"
PORT="${2:-4556}"

if [ -z "$WORK" ]; then
    WORK="$(mktemp -d /tmp/xcwork.XXXXXX)"
fi
cp "$HERE/XC.COM" "$HERE/XFER.COM" "$WORK/" 2>/dev/null || true

CONF="$(mktemp /tmp/xcdosbox.XXXXXX.conf)"
cat > "$CONF" <<EOF
[sdl]
output=surface
autolock=false
[dosbox]
machine=svga_s3
memsize=1
[cpu]
cputype=8086_prefetch
cycles=max
[serial]
serial1=nullmodem port:$PORT transparent:1
[autoexec]
mount c $WORK
c:
XC.COM 9600 1
EOF

if [ "${HEADLESS:-0}" = "1" ] || [ -z "$DISPLAY" ]; then
    export SDL_VIDEODRIVER=dummy
fi
echo "workdir: $WORK"
echo "config:  $CONF"
echo "COM1    -> tcp 127.0.0.1:$PORT  (host.py --tcp 127.0.0.1:$PORT)"
exec dosbox-x -conf "$CONF" -exit
