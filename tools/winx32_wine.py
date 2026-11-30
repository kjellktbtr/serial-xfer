#!/usr/bin/env python3
# Copyright (C) 2026 Kjell Kristian Grane Torgersen
# SPDX-License-Identifier: GPL-2.0-only
"""A Wine bench for WINX32.EXE: the same protocol checks as the QEMU bench.

Why this exists: the QEMU bench (tools/winx_bench.py) boots a whole Windows and
takes ~25-90 s per cycle.  Wine starts the same agent in about a second, which
makes it the bench to use while changing the agent's protocol code.  Both test
the same thing -- host.py driving a real agent binary -- so passing here and
there is the same evidence, just faster.

The one difference is the port: WINX32.EXE opens CreateFile("COM1") and this
script maps that name to a pty it owns, so the host sees a serial line.  See
tools/winx32_wine.sh for the two Wine traps (registry over symlink, and killing
a stale instance).

Usage
-----
    tools/winx32_wine.py up            # start, wait for the agent
    tools/winx32_wine.py check         # protocol check, like the QEMU bench
    tools/winx32_wine.py down          # stop it

    from winx32_wine import WineBench
    with WineBench().up().link() as link:
        print(link.info())

Environment
-----------
    WINX32_HOME   bench directory (default ~/xcwork/winx32-bench). Kept out of
                  /tmp on purpose: a Wine prefix is ~200 MB and /tmp is a
                  tmpfs on this machine, which filled up entirely during
                  development.
    WINX_WINE_DISPLAY   X display for the agent's window (default :99, started
                  with Xvfb if nothing is there).
"""

from __future__ import annotations

import contextlib
import os
import select
import shutil
import signal
import subprocess
import sys
import time
import tty
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import host

ROOT = Path(__file__).resolve().parent.parent
HOME = Path(os.environ.get("WINX32_HOME", Path.home() / "xcwork/winx32-bench"))
PREFIX = HOME / "prefix"
EXE = ROOT / "WINX32.EXE"
DISPLAY_NUM = os.environ.get("WINX_WINE_DISPLAY", ":99")
AGENT_NAME = "WINX32.EXE"


def log(msg: str) -> None:
    print(msg, flush=True)


def wine_env() -> dict[str, str]:
    env = dict(os.environ)
    env["WINEPREFIX"] = str(PREFIX)
    env["WINEDEBUG"] = "-all"
    env["DISPLAY"] = DISPLAY_NUM
    return env


def sh(cmd: str, check: bool = False, env: dict | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, shell=True, env=env or wine_env(), capture_output=True,
                          text=True, check=check)


class PtyTransport:
    """The Transport that host.Link drives: a pty pair, our end of the cable.

    Keeps a read buffer, because a pty does not deliver one frame at a time:
    the agent's reply is often already queued behind the ACK we were waiting
    for, so `read_until(b"\x00")` can return the ACK AND the first bytes of the
    next frame.  Returning that unsplit makes host._read_frame() see a buffer
    that does not end in the delimiter, report "timeout/garbage while reading an
    agent stream", and give up in microseconds -- which is exactly how the first
    screen capture failed here while every request/reply pair before it worked.
    """

    def __init__(self, master: int) -> None:
        self.master = master
        self.buf = b""

    def send(self, data: bytes) -> None:
        os.write(self.master, data)

    def _fill(self, timeout: float) -> bool:
        ready, _, _ = select.select([self.master], [], [], timeout)
        if not ready:
            return False
        self.buf += os.read(self.master, 65536)
        return True

    def read_until(self, term: bytes, timeout: float = 4.0) -> bytes:
        """Wait for `term` for the whole `timeout`, not just the first poll.

        The first version returned b"" as soon as a single 100 ms poll came up
        empty, which made every reply slower than 100 ms look like a dead link:
        `T_EXEC` blocks the agent's message loop for the command's run time, so
        the reply there is seconds late by design and always failed.  A real
        serial port does not behave that way either -- host.SerialTransport
        keeps reading until its deadline -- so this loops until `timeout` and
        only then hands back an empty result.
        """
        end = time.time() + timeout
        while True:
            i = self.buf.find(term)
            if i >= 0:
                out, self.buf = self.buf[:i + len(term)], self.buf[i + len(term):]
                return out
            left = end - time.time()
            if left <= 0:
                return b""
            self._fill(min(0.1, left))

    def drain(self) -> int:
        """Throw away whatever is left from a previous session."""
        n = len(self.buf)
        self.buf = b""
        while self._fill(0.02):
            n += len(self.buf)
            self.buf = b""
        return n


class WineBench:
    def __init__(self) -> None:
        self.master = -1
        self.slave = -1
        self.proc: subprocess.Popen | None = None

    # --- lifecycle --------------------------------------------------------

    def _stop_stale(self) -> None:
        """Kill a previous agent.

        `wineserver -k` alone is not enough: it went away and left the old
        WINX32.EXE running, which then held the pty and answered every request
        while a fresh instance failed to open the port.  Match the exe name, and
        exclude this script's own command line.
        """
        subprocess.run("pkill -f '[W]INX32.EXE'", shell=True)
        subprocess.run("wineserver -k", shell=True, env=wine_env())
        time.sleep(1.0)

    def _open_pty(self) -> None:
        import pty
        self.master, self.slave = pty.openpty()
        tty.setraw(self.master)
        tty.setraw(self.slave)

    def _map_com1(self) -> str:
        """Point Wine's COM1 at our pty, in the registry.

        The dosdevices/com1 symlink is rewritten by Wine at start-up (observed
        repeatedly: com1 went back to /dev/ttyS0, the host's real serial port),
        so the registry key is the one that holds.
        """
        path = os.ttyname(self.slave)
        r = sh(f'wine reg add "HKLM\\Software\\Wine\\Ports" /v COM1 /t REG_SZ '
               f'/d {path} /f')
        q = sh('wine reg query "HKLM\\Software\\Wine\\Ports" /v COM1')
        if path not in q.stdout:
            raise RuntimeError(f"Wine did not accept the port mapping:\n{q.stdout}{q.stderr}")
        return path

    def _start_xvfb(self) -> None:
        if sh(f"xdpyinfo -display {DISPLAY_NUM}").returncode == 0:
            return
        subprocess.Popen(
            ["Xvfb", DISPLAY_NUM, "-screen", "0", "1024x768x24"],
            stdout=open(HOME / "xvfb.log", "w"), stderr=subprocess.STDOUT,
            start_new_session=True)
        for _ in range(50):
            if sh(f"xdpyinfo -display {DISPLAY_NUM}").returncode == 0:
                return
            time.sleep(0.2)
        raise RuntimeError("Xvfb did not come up")

    def up(self, timeout: float = 60.0) -> WineBench:
        HOME.mkdir(parents=True, exist_ok=True)
        if not EXE.exists():
            raise RuntimeError(f"{EXE} is missing -- run `make winx32`")
        self._stop_stale()
        self._start_xvfb()
        self._open_pty()
        mapped = self._map_com1()
        log(f"COM1 -> {mapped}")

        run_dir = PREFIX / "drive_c" / "winx32"
        run_dir.mkdir(parents=True, exist_ok=True)
        for name in (AGENT_NAME, "WINX.DAT", "SHOT.RLE"):
            with contextlib.suppress(FileNotFoundError):
                (run_dir / name).unlink()
        shutil.copy(EXE, run_dir / AGENT_NAME)

        self.proc = subprocess.Popen(
            ["wine", AGENT_NAME], cwd=str(run_dir), env=wine_env(),
            stdout=open(HOME / "wine.log", "w"), stderr=subprocess.STDOUT,
            start_new_session=True)

        # The agent sends a lone ACK at start-up and answers T_VERSION; waiting
        # for the version reply is the honest readiness test (a file in the
        # guest proves nothing -- a previous run wrote WINX.DAT every second
        # while the port was mapped to the wrong device).
        end = time.time() + timeout
        while time.time() < end:
            with self.link() as link:
                if link.query_version():
                    log(f"agent answering, protocol v{link.proto_version}")
                    return self
            time.sleep(1.0)
        raise RuntimeError(f"no agent after {timeout:.0f}s -- see {HOME / 'wine.log'}")

    def down(self) -> None:
        self._stop_stale()
        if self.proc and self.proc.poll() is None:
            with contextlib.suppress(ProcessLookupError):
                os.killpg(os.getpgid(self.proc.pid), signal.SIGTERM)

    @contextlib.contextmanager
    def link(self):
        """A fresh Link every time.

        Reusing one is a trap the QEMU bench documents: the pty still holds the
        previous session's bytes, so a reused Link reads garbage and reports
        version 0 straight after a successful v3.
        """
        transport = PtyTransport(self.master)
        transport.drain()
        yield host.Link(transport)

    # --- tests ------------------------------------------------------------

    def check(self) -> bool:
        ok = True

        def expect(cond: bool, what: str, detail: str = "") -> None:
            nonlocal ok
            mark = "PASS" if cond else "FAIL"
            print(f"  [{mark}] {what}" + (f" — {detail}" if detail else ""), flush=True)
            if not cond:
                ok = False

        with self.link() as link:
            ver = link.query_version()
            expect(ver == 3, "version handshake", str(ver))

            info = link.info()
            first = info.splitlines()[0] if info else ""
            expect("WINX" in first, "info mentions the agent", first)
            expect("CreateFile" in info,
                   "the Win32 build says how it reaches the port",
                   next((ln for ln in info.splitlines() if ln.startswith("Port ")), ""))

            times = []
            for _ in range(8):
                t0 = time.time()
                link.query_version()
                times.append((time.time() - t0) * 1000)
            expect(times and max(times) < 500,
                   "8 version queries answered",
                   f"{min(times):.0f}-{max(times):.0f} ms each")

            geom = link.screen(mode=2)[0].decode("latin1", "replace")
            expect("win " in geom, "geometry report", geom)

            # Win32 is always protected mode, so mode 9 (the B800 text page) must
            # be refused rather than fault.
            reply = link.screen(mode=9)[0].decode("latin1", "replace")
            expect("ERR" in reply, "mode 9 refused, not fatal", reply)
            expect(link.query_version() == 3, "still answering after mode 9")

            data, status = link.screen(mode=0)
            text = data.decode("latin1", "replace")
            expect(text.startswith("WXR2 SHOT.RLE ") and status == 0,
                   "capture produced a file", text)

            # The capture lands in the guest's own directory as SHOT.RLE; fetch
            # it off the filesystem and decode it, because the protocol cannot
            # carry it (WINX has no file API -- that is what XC.COM adds).
            shot = PREFIX / "drive_c" / "winx32" / "SHOT.RLE"
            expect(shot.is_file() and shot.stat().st_size > 1000,
                   "SHOT.RLE is in the guest",
                   f"{shot.stat().st_size:,} B" if shot.is_file() else "missing")

            # --- the file API -------------------------------------------
            # This is what makes the agent usable from a modern computer, and
            # what mountfs.py is built on.  Both directions are checked against
            # the guest's own filesystem, so "the protocol said OK" is not the
            # evidence -- the bytes on the disk are.
            guest = PREFIX / "drive_c" / "winx32"
            entries = link.list_dir("*.*")
            names = [n for n, _, _, _ in entries if n not in (".", "..")]
            expect(bool(names), "listing has entries", str(sorted(names)[:6]))
            expect(all(mt is not None for n, _, _, mt in entries
                       if n not in (".", "..")),
                   "listing carries dates")

            payload = bytes(range(256)) * 47 + b"tail"      # 12,036 B, binary
            src = HOME / "bench_up.bin"
            src.write_bytes(payload)
            link.upload_file_once(str(src), "BENCHUP.BIN")
            disk = guest / "BENCHUP.BIN"
            expect(disk.is_file() and disk.read_bytes() == payload,
                   "upload is byte-identical on the guest disk",
                   f"{disk.stat().st_size:,} B" if disk.is_file() else "missing")

            back = HOME / "bench_down.bin"
            link.download_file_once("BENCHUP.BIN", str(back))
            expect(back.read_bytes() == payload, "download round-trips",
                   f"{back.stat().st_size:,} B")

            expect(link.pread("BENCHUP.BIN", 100, 50) == payload[100:150],
                   "ranged read")
            link.pwrite("BENCHR.TXT", 0, b"0123456789")
            link.pwrite("BENCHR.TXT", 5, b"XYZ")
            expect(link.pread("BENCHR.TXT", 0, 12) == b"01234XYZ89",
                   "ranged write overwrites in place")
            link.create_empty("BENCHE.TXT")
            expect(link.pread("BENCHE.TXT", 0, 1) == b"",
                   "an empty write creates a 0-byte file")

            link.mkdir("BENCHDIR")
            expect((guest / "BENCHDIR").is_dir(), "mkdir")
            link.rename("BENCHR.TXT", "BENCHM.TXT")
            expect((guest / "BENCHM.TXT").is_file(), "rename")
            link.delete("BENCHM.TXT")
            link.delete("BENCHE.TXT")
            link.delete("BENCHUP.BIN")
            expect(not (guest / "BENCHM.TXT").exists(), "delete")
            link.rmdir("BENCHDIR")
            expect(not (guest / "BENCHDIR").exists(), "rmdir")

            # T_MSG/T_RAW have no DOS screen to print on, so they go to the
            # status window; they must still be ACKed or host.py's transfer
            # summary is silently NAKed.
            link.message("bench says hello")
            link.raw(b"bench raw line\r\n")
            expect(True, "T_MSG and T_RAW are ACKed")

            # T_EXEC blocks the agent's message loop, so the first reply is the
            # command's own run time -- keep the deadline above it.
            link.timeout = 30.0
            link.xact(host.T_EXEC, b"ECHO WINXBENCH\x00\x01")
            out, status = link.read_stream()
            expect(b"WINXBENCH" in out and status == 0,
                   "exec returns the command's output", out.decode("latin1").strip()[:40])
            link.timeout = 8.0

            expect(link.query_version() == 3, "still answering after the file API")

        if ok:
            with self.link() as link:
                # A request type this agent does not implement must be NAKed, not
                # ACKed: an empty ACK reads as "done, zero bytes" and made an
                # upload look like a CRC failure.  T_TSR (23) is the right probe
                # now that files/exec/raw are implemented -- a resident mode is
                # meaningless for a Windows application and is deliberately not
                # there.  host.py does not gate it, so the NAK comes off the wire.
                try:
                    link.xact(host.T_TSR, b"\x00")
                    expect(False, "unsupported type is NAKed", "T_TSR was accepted")
                except OSError as e:
                    expect("no ACK" in str(e), "unsupported type is NAKed", str(e)[:60])
                expect(link.query_version() == 3, "still answering after a NAK")

        print("\n" + ("all checks passed" if ok else "FAILURES"), flush=True)
        return ok


def main(argv: list[str]) -> int:
    cmd = argv[0] if argv else "up"
    bench = WineBench()
    if cmd == "up":
        bench.up()
        return 0
    if cmd == "check":
        bench.up()
        try:
            return 0 if bench.check() else 1
        finally:
            bench.down()
    if cmd == "down":
        bench.down()
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
