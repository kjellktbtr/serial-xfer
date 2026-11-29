#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Emulator harness for XC.COM: boot the agent in DOSBox-X with COM1 on a TCP
nullmodem and hand host.py a connected Link.

    with XcDosbox(workdir) as xc:
        xc.link.exec("DIR")
"""

from __future__ import annotations

import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(ROOT))
import host  # noqa: E402


class XcDosbox:
    def __init__(self, workdir: Path | str, port: int = 4556,
                 agent: str = "XC.COM 9600 1", boot_wait: float = 8.0,
                 log: str | None = None, extra_autoexec: list[str] | None = None):
        self.workdir = Path(workdir)
        self.port = port
        self.agent = agent
        self.boot_wait = boot_wait
        self.log = Path(log) if log else Path(
            tempfile.mkstemp(prefix="xcdosbox", suffix=".log")[1])
        self.extra_autoexec = extra_autoexec or []
        self.proc: subprocess.Popen | None = None
        self.sock: socket.socket | None = None
        self.link: host.Link | None = None
        self.conf: Path | None = None

    def _conf(self, path: Path) -> None:
        lines = [
            "[sdl]", "output=surface", "autolock=false",
            "[dosbox]", "machine=svga_s3", "memsize=1",
            "[cpu]", "cputype=8086_prefetch", "cycles=max",
            "[serial]", f"serial1=nullmodem port:{self.port} transparent:1",
            "[autoexec]",
            f"mount c {self.workdir}",
            "c:",
            *self.extra_autoexec,
        ]
        if self.agent:
            lines.append(self.agent)
        path.write_text("\n".join(lines) + "\n")

    @staticmethod
    def free_port() -> int:
        s = socket.socket()
        s.bind(("127.0.0.1", 0))
        p = s.getsockname()[1]
        s.close()
        return p

    def __enter__(self) -> XcDosbox:
        conf = Path(tempfile.mkstemp(prefix="xcconf", suffix=".conf")[1])
        self._conf(conf)
        self.conf = conf
        env = {"SDL_VIDEODRIVER": "dummy", "SDL_AUDIODRIVER": "dummy",
               "HOME": str(Path.home()), "PATH": "/usr/local/bin:/usr/bin:/bin"}
        self.proc = subprocess.Popen(
            ["dosbox-x", "-conf", str(conf), "-exit"],
            stdout=open(self.log, "wb"), stderr=subprocess.STDOUT, env=env,
        )
        # DOSBox's nullmodem server accepts exactly one client: connect once
        # (probing with a throwaway socket breaks the link) and keep it.
        time.sleep(self.boot_wait)
        self.connect()
        return self

    def connect(self) -> host.Link:
        """Connect once and wait until the agent answers the version query."""
        sock = None
        deadline = time.time() + 45
        while sock is None and time.time() < deadline:
            try:
                sock = socket.create_connection(("127.0.0.1", self.port), timeout=2)
            except OSError:
                time.sleep(0.4)
        if sock is None:
            raise OSError("cannot connect to 127.0.0.1:%d" % self.port)
        sock.settimeout(4.0)
        link = host.Link(host.SocketTransport(sock), retries=3, timeout=4.0)
        for _ in range(30):
            if link.query_version() >= 2:
                self.sock, self.link = sock, link
                return link
            time.sleep(1.0)
        sock.close()
        raise OSError("agent did not answer on 127.0.0.1:%d (see %s)"
                      % (self.port, self.log))

    def __exit__(self, *exc) -> None:
        try:
            if self.sock:
                self.sock.close()
        except OSError:
            pass
        if self.proc:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        if self.conf:
            try:
                self.conf.unlink()
            except OSError:
                pass


def main() -> int:
    """Smoke test: boot, query version, info, dir."""
    import argparse

    ap = argparse.ArgumentParser()
    ap.add_argument("workdir", nargs="?", default="/tmp/xcw")
    ap.add_argument("--port", type=int, default=4556)
    args = ap.parse_args()
    with XcDosbox(args.workdir, args.port) as xc:
        print("version:", xc.link.query_version())
        print("info:", xc.link.info())
        for name, attr, size, mt in xc.link.list_dir("*.*"):
            print(f"  {name:<14} {size:>8} {attr:#04x}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
