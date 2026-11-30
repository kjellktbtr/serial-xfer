#!/bin/bash
# Copyright (C) 2026 Kjell Kristian Grane Torgersen
# SPDX-License-Identifier: GPL-2.0-only
#
# Probe: does Wine route raw port I/O on 0x3F8 to a virtual COM port?
# Answer (2026-11-30): no. Every UART register reads 0xFF, so DR is permanently
# set and rx_poll() consumes garbage at ~31 000 B/s. See docs/wiki/winx-bench.md.
# Method: WINX.EXE's "raw" counter only rises when the UART reports "data
# ready", so it distinguishes the two cases on its own:
#   - real 16550 emulation -> raw flat while idle, rises when we write
#   - no emulation         -> raw climbs constantly (LSR reads back as 0xFF)
set -u
W=${W:-/tmp/winx-wine-probe}
mkdir -p "$W"
exec >"$W/log.txt" 2>&1
echo "=== start $(date +%T) ==="

export WINEDEBUG=-all
export DISPLAY=:99
export WINEPREFIX=${WINEPREFIX:-$W/prefix}
cd "$W" || exit 1

pkill -f 'socat.*wt2' 2>/dev/null; sleep 0.5
rm -f ttyW ttyM
socat PTY,link=$W/ttyW,raw,echo=0 PTY,link=$W/ttyM,raw,echo=0 >socat.log 2>&1 &
SOCAT=$!
for _ in $(seq 30); do [ -e ttyW ] && [ -e ttyM ] && break; sleep 0.2; done
echo "ttyW -> $(readlink ttyW)   ttyM -> $(readlink ttyM)"

echo "-- Wine Ports before --"
timeout 30 wine reg query 'HKLM\Software\Wine\Ports' 2>&1 | head -4
timeout 30 wine reg add 'HKLM\Software\Wine\Ports' /v COM1 /t REG_SZ /d "$W/ttyW" /f
timeout 30 wine reg add 'HKLM\Software\Wine\Ports' /v COM2 /t REG_SZ /d "$W/ttyW" /f
echo "-- Wine Ports after --"
timeout 30 wine reg query 'HKLM\Software\Wine\Ports' 2>&1 | head -4

cp -f /home/kjell/git/serial-xfer/WINX.EXE .
rm -f WINX.DAT
timeout 200 wine WINX.EXE >wine.log 2>&1 &
sleep 10

raw_of() {
    tr -d '\r' < WINX.DAT 2>/dev/null | sed -n 's/.*raw \([0-9]*\).*/\1/p' | head -1
}
echo "idle A: $(raw_of)"
sleep 4
echo "idle B: $(raw_of)"

echo "== writing 5 bytes into the guest-side pty =="
printf 'HELLO' > ttyM
sleep 4
echo "after write 1: $(raw_of)"
printf '0123456789ABCDEF' > ttyM
sleep 4
echo "after write 2: $(raw_of)"

pkill -f 'wine.*WINX' 2>/dev/null
kill $SOCAT 2>/dev/null
sleep 1
echo "-- wine.log --"
grep -viE 'MESA|DRI3|pci id' wine.log | tail -8
echo "=== done $(date +%T) ==="
