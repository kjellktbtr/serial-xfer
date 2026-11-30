#!/bin/bash
# Copyright (C) 2026 Kjell Kristian Grane Torgersen
# SPDX-License-Identifier: GPL-2.0-only
#
# Run WINX32.EXE (the Win32/Wine build) under Wine with COM1 on a pty, so the
# real protocol can be driven with host.py -- the fast bench for a slow laptop.
#
# Why this works when the Win16 build cannot: WINX.EXE drives the 16550 with
# `in`/`out`, which under Wine hit the HOST's I/O ports.  WINX32.EXE opens
# CreateFile("COM1") and uses COMMTIMEOUTS, so Wine maps the DOS device name
# through its own dosdevices/registry and reads never block.  See xcserial.h.
#
# TWO THINGS THAT WILL BITE
# -------------------------
# 1. **The dosdevices symlink is not enough.**  Wine rewrites
#    $WINEPREFIX/dosdevices/comX at start-up (it pointed com1 back at
#    /dev/ttyS0, the machine's real port, twice during development -- the run
#    looked dead while the agent's own log said "OpenComm ok").  The mapping
#    that survives is the registry key, so that is what this script sets.
# 2. **Stopping matters.**  `wineserver -k` can leave the previous WINX32.EXE
#    running: a stale instance kept answering WINX.DAT with "idle for 236 s"
#    while a freshly started one failed to open the port.  Kill by the exe name
#    before starting, and check the log afterwards.
#
# Usage:
#   tools/winx32_wine.py up          # start, wait for the agent to answer
#   tools/winx32_wine.py check       # full protocol check (the QEMU bench's
#                                    #   checks, run against Wine)
#   tools/winx32_wine.py down        # stop the agent
#
# Exit status is 0 only when the agent answered.

set -u
exec python3 "$(dirname "$0")/winx32_wine.py" "$@"
