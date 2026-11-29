#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Write XC.COM and XFER.COM onto a copy of a bootable MS-DOS floppy image.

Usage:
    python3 tools/make_toolkit_disk.py [-o toolkit.img] [--boot IMAGE]

Defaults: boot image /home/kjell/dos/alleycat/qemu/dos-base.img,
output ./toolkit.img (1.44 MB FAT12).  Both agents, a README.TXT and an
AUTOEXEC.BAT that leaves the machine at a plain A: prompt are written into
the root directory using the dependency-free FAT12 helper from the pyc project.
"""

from __future__ import annotations

import argparse
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FAT12_HELPER = Path("/home/kjell/git/pyc/tools/fat12img.py")
DEFAULT_BOOT = Path("/home/kjell/dos/alleycat/qemu/dos-base.img")

README = """\
serial-xfer toolkit disk
========================
XC.COM    serial agent in C (protocol v2): files, dirs, exec, screen
          capture, sector imaging.  Usage: XC [baud [com]]
XFER.COM  the original hand-written assembly agent (protocol v1).

Both agents listen on COM1 at 9600 8N1 by default and are driven from a
modern host with host.py over a null-modem cable:

    python3 host.py --port /dev/ttyUSB0 info
    python3 host.py --port /dev/ttyUSB0 dir C:\\
    python3 host.py --port /dev/ttyUSB0 upload ./mydir
    python3 host.py --port /dev/ttyUSB0 exec "DIR"
    python3 host.py --port /dev/ttyUSB0 screen shot.png

Press Q on the DOS keyboard to stop an agent.
"""


def load_fat12(path: Path):
    if not FAT12_HELPER.exists():
        sys.exit(f"FAT12 helper not found: {FAT12_HELPER}")
    sys.path.insert(0, str(FAT12_HELPER.parent))
    from fat12img import Fat12

    return Fat12(path)


def main() -> int:
    ap = argparse.ArgumentParser(description="build a toolkit floppy image")
    ap.add_argument("-o", "--output", default="toolkit.img")
    ap.add_argument("--boot", default=str(DEFAULT_BOOT))
    ap.add_argument("--no-build", action="store_true",
                    help="do not rebuild XC.COM/XFER.COM first")
    args = ap.parse_args()

    if not args.no_build:
        for target in ("XC.COM", "XFER.COM"):
            if not (ROOT / target).exists():
                print(f"building {target} ...")
                subprocess.run(["make", target], cwd=ROOT, check=True)

    for agent in ("XC.COM", "XFER.COM"):
        if not (ROOT / agent).exists():
            sys.exit(f"{agent} missing -- run make xc / make all first")

    boot = Path(args.boot)
    if not boot.exists():
        sys.exit(f"boot image not found: {boot}")

    img = load_fat12(boot)
    out = Path(args.output).resolve()
    img.write("XC.COM", (ROOT / "XC.COM").read_bytes())
    img.write("XFER.COM", (ROOT / "XFER.COM").read_bytes())
    img.write("README.TXT", README.replace("\n", "\r\n").encode("ascii"))
    # leave the operator at a plain prompt; nothing starts automatically
    img.write("AUTOEXEC.BAT", b"@echo off\r\nPROMPT $P$G\r\n")
    img.save(out)

    data = out.read_bytes()
    bps = struct.unpack_from("<H", data, 11)[0]
    print(f"wrote {out} ({len(data)} bytes, {bps} bytes/sector)")
    for name, size in load_fat12(out).list():
        if name in ("XC.COM", "XFER.COM", "README.TXT", "AUTOEXEC.BAT"):
            print(f"  {name:<12} {size} bytes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
