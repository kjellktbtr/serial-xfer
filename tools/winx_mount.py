#!/usr/bin/env python3
# Copyright (C) 2026 Kjell Kristian Grane Torgersen
# SPDX-License-Identifier: GPL-2.0-only
"""Mount a Windows 3.x machine running WINX.EXE as a local directory.

This is mountfs.py with the plumbing filled in for the one thing that makes a
real machine different from a bench: the serial device has to be chosen, and the
agent has to be running first.  Nothing here is WINX-specific -- the same
command mounts an XC.COM box -- but WINX is the interesting case, because until
it learned T_LIST/T_GET/T_PREAD/T_PWRITE there was nothing to mount.

    tools/winx_mount.sh --port /dev/ttyS0 --baud 57600 /mnt/pocket
    # ... use it like a directory ...
    fusermount -u /mnt/pocket

Patience is the price of 2.5 KB/s.  The crawler walks the whole tree before
returning, and every directory costs a round trip, so mount C:\\DOS rather than
C:\\ when the tree is deep.  File *contents* are fetched on demand, so `ls` and
`stat` are instant once the crawl has finished and a 12 KB file takes ~5 s to
open for reading.

WINX specifics worth knowing before you wonder why something is missing:

  * relative paths resolve next to WINX.EXE (the agent chdir()s there at
    start-up), so the mount root defaults to the agent's own directory;
  * T_EXEC blocks the agent for the command's run time, so keep a command
    prompt on that machine out of the way while transferring;
  * 8.3 names only -- the mount uppercases, as DOS does.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

AGENT_EXE = ROOT / "WINX.EXE"


def agent_is_there(link: object) -> int:
    """Return the agent's protocol version, or 5 on error (printed as "no")."""
    try:
        return link.query_version()
    except OSError:
        return 0


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(
        description="mount a Windows 3.x / DOS machine's files over serial",
        formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__)
    ap.add_argument("mountpoint")
    ap.add_argument("--port", help="serial device, e.g. /dev/ttyS0")
    ap.add_argument("--baud", type=int, default=57600)
    ap.add_argument("--tcp", help="emulator serial as host:port")
    ap.add_argument("--socket", help="emulator serial as a Unix socket")
    ap.add_argument("--root", default="",
                    help="remote base path (default: the agent's own directory)")
    ap.add_argument("--check", action="store_true",
                    help="only report whether the agent answers, then exit")
    args = ap.parse_args(argv)

    import host  # imported here so --help works without pyserial installed

    if args.socket:
        transport = host.SocketTransport.unix(args.socket)
    elif args.tcp:
        h, _, p = args.tcp.rpartition(":")
        transport = host.SocketTransport.tcp(h, int(p))
    elif args.port:
        transport = host.SerialTransport(args.port, args.baud)
    else:
        sys.exit("one of --port / --tcp / --socket is required")

    link = host.Link(transport, timeout=20.0)
    version = agent_is_there(link)
    if not version:
        sys.exit(f"no agent answered on {args.port or args.tcp or args.socket}"
                 "\n  start it on the target first (WIN WINX.EXE, or XC 57600)")
    print(f"agent answers, protocol v{version}", flush=True)

    if args.check:
        print(link.info())
        return 0

    mountpoint = Path(args.mountpoint)
    if not mountpoint.is_dir():
        sys.exit(f"{mountpoint} is not a directory")

    # Absolute paths are what mountfs.RemoteFS wants; "" means "the agent's
    # current directory", which WINX sets to the directory it was started from.
    root = args.root
    if not root:
        root = "."
        print("root: the agent's own directory "
              "(pass --root 'C:\\DIR' to mount something else)", flush=True)

    import mountfs  # needs fusepy only at this point
    rfs = mountfs.RemoteFS(link, root)
    print(f"crawling {root} ...", flush=True)
    rfs.start()

    try:
        from fuse import FUSE
    except ImportError:
        sys.exit("fusepy is missing: uv pip install --python .venv/bin/python fusepy")

    print(f"mounted on {mountpoint} — unmount with: fusermount -u {mountpoint}",
          flush=True)
    # mountfs builds the FUSE operations object in a private helper; there is no
    # public constructor and this is the only entry point it offers.
    FUSE(mountfs._build_fuse_ops(rfs), str(mountpoint),  # noqa: SLF001
        foreground=True, nothreads=False)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
