#!/bin/bash
# Copyright (C) 2026 Kjell Kristian Grane Torgersen
# SPDX-License-Identifier: GPL-2.0-only
#
# Mount a machine running WINX.EXE (or XC.COM) as a local directory.
#
#   tools/winx_mount.sh --port /dev/ttyS0 --baud 57600 /mnt/pocket
#   fusermount -u /mnt/pocket
#
# The whole tree is crawled before this returns, so start with a small
# directory (`--root 'C:\DOS'`) at 2.5 KB/s rather than all of C:\.
#
# Thin wrapper: the work is in tools/winx_mount.py, which explains the WINX
# specific behaviour (relative paths, T_EXEC blocking, 8.3 names).

set -u
exec python3 "$(dirname "$0")/winx_mount.py" "$@"
