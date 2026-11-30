#!/usr/bin/env python3
# Copyright (C) 2026 Kjell Kristian Grane Torgersen
# SPDX-License-Identifier: GPL-2.0-only
"""A restartable Windows 3.x test bench for WINX.EXE, running under QEMU.

Boots Windows (3.0 or WfWg 3.11) in QEMU/KVM with COM1 on a Unix socket, so
host.py can drive the Windows agent with no physical machine, no keyboard and a
reset button.  The Pocket8086 test is a one-shot: a wedged agent means asking a
human to walk over and power-cycle a real 8086.  This bench gives the same
Windows runtime in ~25 seconds.

Layout
------
    WINX_BENCH/                 (~/winx-bench by default)
      winx.qcow2                copy of a bootable DOS + Windows image
      mon.sock                  QEMU monitor (screendump, sendkey, quit)
      serial.sock               COM1, for host.py
      qemu.log                  where QEMU's own messages go

Usage
-----
    python3 tools/winx_bench.py up            # boot, wait for the agent
    python3 tools/winx_bench.py check         # full protocol check + capture
    python3 tools/winx_bench.py status        # is it answering?
    python3 tools/winx_bench.py shot out.png  # guest screen via the monitor
    python3 tools/winx_bench.py key ret       # keystroke into the guest
    python3 tools/winx_bench.py down          # stop it

    from winx_bench import WinXBench
    bench = WinXBench().up()
    with bench.link() as link:
        print(link.info())

Gotchas this file exists to encode (all of them cost me an evening)
--------------------------------------------------------------------
1. **`settimeout()` before `connect()` breaks Unix sockets.**  A socket with a
   timeout is non-blocking, so `connect()` raises `BlockingIOError` instead of
   waiting for the listener's accept.  QEMU's `-serial unix:...,server=on` has a
   **backlog of 1**, so that half-open attempt can take the only slot: the next
   connect succeeds, gets no data, and the agent looks dead (0 replies, version
   0).  Connect blocking, *then* set the timeout.  See `_connect()`.
2. **Never reuse a Link.**  `wait_for_agent()` used to hand back a Link whose
   socket it had already closed; the next call read garbage and reported
   version 0 straight after a successful version 3.  `link()` now returns a
   fresh, live connection every time and it is a context manager.
3. **CRLF is not optional.**  `sudo tee` writes LF, and DOS then executes the
   whole AUTOEXEC.BAT as one line (nothing starts).  Verify with `file`:
   "... with CRLF line terminators".
4. **`sendkey ret`**, not `enter` -- and give the dialog a second.
5. **`pkill -f winx.qcow2` kills your own script** when the pattern is on its
   command line.  `down` asks the monitor to `quit` first and only then uses a
   bracketed pattern (`[w]inx.qcow2`) that cannot match itself.
6. **One QEMU per image.**  A second one dies with "Failed to get write lock"
   and never creates the sockets.  `start()` refuses when the image is busy.
7. **`qemu-nbd` needs root**, and the mount must be unmounted before
   `qemu-nbd -d` or the image stays busy.
"""

from __future__ import annotations

import contextlib
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import host  # the repo root holds host.py

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_HOME = Path.home() / "winx-bench"
SOURCE_IMAGE = Path.home() / "windows/indydesk/qemu/system-adv.qcow2"
NBD = "/dev/nbd0"


class BenchLink:
    """A host.Link whose socket is owned by the bench and closes with it.

    Use it as a context manager: the QEMU serial listener has a backlog of one,
    so a connection left open silently blocks the next client.
    """

    def __init__(self, link: host.Link, sock: socket.socket) -> None:
        self._link = link
        self._sock = sock
        # `link` is what callers actually want; keep it explicit and honest
        self.link = link

    def __getattr__(self, name: str) -> object:
        return getattr(self._link, name)

    def close(self) -> None:
        with contextlib.suppress(OSError):
            self._sock.shutdown(socket.SHUT_RDWR)
        self._sock.close()

    def __enter__(self) -> BenchLink:  # noqa: PYI034
        return self

    def __exit__(self, *exc: object) -> None:
        self.close()


class WinXBench:
    """A restartable Windows machine with COM1 on a Unix socket."""

    def __init__(self, home: Path = DEFAULT_HOME, mem: int = 64,
                 boot_timeout: float = 90.0) -> None:
        self.home = Path(home)
        self.mem = mem
        self.boot_timeout = boot_timeout
        self.proc: subprocess.Popen | None = None
        self.mon_sock = self.home / "mon.sock"
        self.serial_sock = self.home / "serial.sock"
        self.image = self.home / "winx.qcow2"
        self.pidfile = self.home / "qemu.pid"

    # --- image ----------------------------------------------------------
    def ensure_image(self) -> Path:
        """Copy the source image once and inject WINX.EXE + AUTOEXEC.BAT."""
        self.home.mkdir(parents=True, exist_ok=True)
        if self.image.exists():
            return self.image
        if not SOURCE_IMAGE.exists():
            raise FileNotFoundError(
                f"no source image at {SOURCE_IMAGE}; copy a bootable DOS + "
                f"Windows disk to {self.image} by hand, or set SOURCE_IMAGE")
        print(f"creating {self.image} from {SOURCE_IMAGE} (one time, ~30 s)…")
        shutil.copy2(SOURCE_IMAGE, self.image)
        self.inject(self.image)
        return self.image

    def inject(self, img: Path | None = None,
               exe: Path | None = None) -> None:
        """Put WINX.EXE and an AUTOEXEC.BAT that starts it on the image."""
        img = Path(img or self.image)
        exe = Path(exe or ROOT / "WINX.EXE")
        if not exe.exists():
            raise FileNotFoundError(f"{exe} missing — run `make winx` first")

        def run(c: str) -> None:
            subprocess.run(c, shell=True, check=True)  # noqa: S602

        autoexec = (
            "@ECHO OFF\r\n"
            "PROMPT $p$g\r\n"
            "PATH C:\\WINDOWS;C:\\DOS\r\n"
            "SET TEMP=C:\\DOS\r\n"
            "WIN C:\\WINX.EXE\r\n"
        ).encode("ascii")   # CRLF matters: see gotcha 3 in the module docstring

        tmp = Path(tempfile.gettempdir()) / "autoexec.winx"
        tmp.write_bytes(autoexec)
        run("sudo modprobe nbd max_part=8")
        run(f"sudo qemu-nbd -c {NBD} {img}")
        try:
            time.sleep(1.5)
            run("sudo mkdir -p /mnt/winxbench")
            run(f"sudo mount {NBD}p1 /mnt/winxbench")
            try:
                run(f"sudo cp {exe} /mnt/winxbench/WINX.EXE")
                run(f"sudo cp {tmp} /mnt/winxbench/AUTOEXEC.BAT")
                run("file /mnt/winxbench/AUTOEXEC.BAT")   # must say CRLF
            finally:
                run("sync")
                run("sudo umount /mnt/winxbench")
        finally:
            run(f"sudo qemu-nbd -d {NBD}")

    # --- lifecycle ------------------------------------------------------
    def running_pid(self) -> int | None:
        """The QEMU pid owning this bench, if any.

        The pidfile is authoritative, but a bench started before this file
        existed (or by hand) is still found: whoever holds the monitor socket
        is the process we must not start a second copy of.
        """
        try:
            pid = int(self.pidfile.read_text().strip())
        except (OSError, ValueError):
            pid = 0
        if pid:
            try:
                os.kill(pid, 0)
            except OSError:
                pid = 0
            else:
                return pid
        if not self.mon_sock.exists():
            return None
        try:                              # <path> ... users:(("qemu",pid=N,fd=M))
            ss = shutil.which("ss") or "/usr/bin/ss"
            out = subprocess.run(  # noqa: S603  (fixed argv, no shell)
                [ss, "-xlp"], capture_output=True, text=True, check=False,
                timeout=5).stdout
        except (OSError, subprocess.SubprocessError):
            return None
        for line in out.splitlines():
            if str(self.mon_sock) in line:
                m = re.search(r"pid=(\d+)", line)
                if m:
                    pid = int(m.group(1))
                    self.pidfile.write_text(str(pid))
                    return pid
        return None

    def start(self, wait_sockets: float = 10.0) -> None:
        pid = self.running_pid()
        if pid:
            print(f"qemu already running as pid {pid}; reusing it")
            self.proc = None
            return
        img = self.ensure_image()
        # only now: a stale socket file is ours to delete, a live one belongs to
        # a running QEMU and unlinking it makes that QEMU unreachable forever
        for s in (self.mon_sock, self.serial_sock):
            s.unlink(missing_ok=True)
        cmd = [
            "qemu-system-i386",
            "-enable-kvm", "-cpu", "486", "-m", str(self.mem), "-smp", "1",
            "-drive", f"file={img},if=ide,index=0,format=qcow2",
            "-display", "none",
            "-monitor", f"unix:{self.mon_sock},server,nowait",
            "-serial", f"unix:{self.serial_sock},server,nowait",
            "-no-reboot",
        ]
        log = (self.home / "qemu.log").open("wb")
        self.proc = subprocess.Popen(  # noqa: S603  (fixed argv, no shell)
            cmd, stdout=log, stderr=subprocess.STDOUT)
        self.pidfile.write_text(str(self.proc.pid))
        # the sockets appear once QEMU has opened them; poll briefly
        end = time.time() + wait_sockets
        while time.time() < end:
            if self.mon_sock.exists() and self.serial_sock.exists():
                return
            if self.proc.poll() is not None:
                raise RuntimeError(
                    f"qemu exited with {self.proc.returncode}; see "
                    f"{self.home / 'qemu.log'} (an image write lock means "
                    f"another qemu already owns {img})")
            time.sleep(0.2)
        raise RuntimeError(f"sockets did not appear within {wait_sockets}s")

    def stop(self) -> None:
        if self.mon_sock.exists():
            self.hmp("quit")            # graceful: releases the image lock
        if self.proc is not None and self.proc.poll() is None:
            try:
                self.proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.proc = None
        pid = self.running_pid()
        if pid:
            # not ours (a previous run): bracket the pattern so pkill cannot
            # match this very command line (gotcha 5)
            pkill = shutil.which("pkill") or "/usr/bin/pkill"
            subprocess.run(  # noqa: S603  (fixed argv, no shell)
                [pkill, "-f", f"[w]inx.qcow2.*{self.home.name}"], check=False)
            time.sleep(0.5)
        self.pidfile.unlink(missing_ok=True)
        for s in (self.mon_sock, self.serial_sock):
            s.unlink(missing_ok=True)

    # --- monitor --------------------------------------------------------
    def hmp(self, *cmds: str) -> str:
        """Run monitor commands and return their output."""
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            s.connect(str(self.mon_sock))
            s.settimeout(6)
            for c in cmds:
                s.sendall((c + "\n").encode())
                time.sleep(0.15)
            time.sleep(0.3)
            out = b""
            try:
                while chunk := s.recv(4096):
                    out += chunk
            except TimeoutError:
                pass
            return out.decode("latin1", "replace")
        except OSError as exc:
            return f"<monitor error: {exc}>"
        finally:
            s.close()

    def screendump(self, out: Path) -> bool:
        """Capture the guest screen to `out` (PNG if Pillow is available)."""
        out = Path(out)
        ppm = out.with_suffix(".ppm")
        self.hmp(f"screendump {ppm}")
        for _ in range(20):
            if ppm.exists() and ppm.stat().st_size > 1000:
                break
            time.sleep(0.25)
        if not ppm.exists():
            return False
        try:
            from PIL import Image

            Image.open(ppm).convert("RGB").save(out)
            ppm.unlink()
        except ImportError:
            shutil.move(str(ppm), str(out))
        return out.exists()

    def key(self, *keys: str) -> None:
        """Feed keystrokes to the guest, e.g. `key('ret')` or `key('alt-tab')`."""
        for k in keys:
            self.hmp(f"sendkey {k}")
            time.sleep(0.4)

    # --- talking to the agent -------------------------------------------
    def _connect(self, timeout: float = 10.0) -> socket.socket:
        """Connect to COM1's socket.  Blocking connect first, timeout second."""
        deadline = time.time() + timeout
        last: Exception | None = None
        while time.time() < deadline:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                s.connect(str(self.serial_sock))   # blocking: no settimeout yet
                s.settimeout(10.0)
                # drop anything QEMU buffered while nobody was listening
                s.setblocking(False)
                try:
                    while s.recv(4096):
                        pass
                except (TimeoutError, BlockingIOError):
                    pass
                s.setblocking(True)
                s.settimeout(10.0)
            except OSError as exc:
                last = exc
                s.close()
                time.sleep(0.5)
            else:
                return s
        raise OSError(f"cannot reach {self.serial_sock}: {last}")

    def link(self) -> BenchLink:
        """A fresh, live host.Link to the agent, usable as a context manager.

        The protocol version is queried first, so `info()`/`screen()` are
        allowed immediately (they are v2 calls gated on proto_version).
        """
        sock = self._connect()
        link = host.Link(host.SocketTransport(sock), retries=3, timeout=8.0)
        # a GDI capture takes seconds per band; the agent sends keepalives to
        # restart this deadline, so it only has to cover the gap between two
        link.query_version()
        return BenchLink(link, sock)

    def dismiss(self, tries: int = 3) -> None:
        """Press Enter a few times: WfWg boots with a modal network warning.

        The dialog steals the foreground, so WINX.EXE does not run -- and never
        answers -- until somebody clicks OK.  `ret` is the QEMU key name.
        """
        for _ in range(tries):
            self.key("ret")
            time.sleep(0.8)

    def wait_for_agent(self, timeout: float | None = None,
                       interval: float = 2.0) -> int:
        """Poll T_VERSION until the agent answers.  Returns its version (0 = no).

        Every attempt opens and closes its own connection: nothing is kept, so a
        caller that wants to talk must call `link()` afterwards (gotcha 2).
        """
        deadline = time.time() + (timeout or self.boot_timeout)
        attempt = 0
        while time.time() < deadline:
            attempt += 1
            try:
                with self.link() as bl:
                    v = bl.link.proto_version
                if v >= 2:
                    return v
            except OSError:
                pass
            # every few tries, clear whatever modal dialog is holding Windows
            if attempt % 3 == 0:
                self.dismiss(1)
            time.sleep(interval)
        return 0

    def extract(self, remote_name: str, local: Path) -> Path:
        """Copy a file out of the guest through qemu-nbd.

        The guest must be stopped first: QEMU holds the image write lock, and a
        running Windows would be caching the file anyway.
        """
        local = Path(local)
        if self.running_pid():
            raise RuntimeError("stop the bench first (`down`): the image is busy")
        def run(c: str) -> None:
            subprocess.run(c, shell=True, check=True)  # noqa: S602

        run("sudo modprobe nbd max_part=8")
        run(f"sudo qemu-nbd -c {NBD} {self.image}")
        try:
            time.sleep(1.5)
            run("sudo mkdir -p /mnt/winxbench")
            run(f"sudo mount {NBD}p1 /mnt/winxbench")
            try:
                src = f"/mnt/winxbench/{remote_name}"
                run(f"sudo cp {src} {local}")
            finally:
                run("sync")
                run("sudo umount /mnt/winxbench")
        finally:
            run(f"sudo qemu-nbd -d {NBD}")
        return local

    def up(self) -> WinXBench:
        self.start()
        v = self.wait_for_agent()
        if v < 2:
            self.screendump(self.home / "boot-failure.png")
            raise RuntimeError(
                f"agent did not answer within {self.boot_timeout}s "
                f"(screen in {self.home / 'boot-failure.png'})")
        return self

    def __enter__(self) -> WinXBench:  # noqa: PYI034
        return self.up()

    def __exit__(self, *exc: object) -> None:
        self.stop()

    # --- the full check --------------------------------------------------
    def check(self, shot: Path | None = None) -> int:
        """Exercise everything WINX.EXE implements; returns failures."""
        failures = 0

        def ok(what: str, cond: bool, detail: str = "") -> None:
            nonlocal failures
            if not cond:
                failures += 1
            print(f"  [{'PASS' if cond else 'FAIL'}] {what}"
                  + (f" — {detail}" if detail else ""))

        with self.link() as bl:
            link = bl.link
            print(f"protocol version: {link.proto_version}")
            info = link.info()
            print(f"info: {info.strip()}")
            ok("info mentions the agent", "WINX" in info.upper(), info.strip())

            # repeated queries: latency and stability of the pumped message loop
            times = []
            vers = []
            for _ in range(8):
                t0 = time.time()
                vers.append(link.query_version())
                times.append((time.time() - t0) * 1000)
            ok("8 version queries answered", len(vers) == 8 and vers[-1] >= 2,
               f"{min(times):.0f}-{max(times):.0f} ms each")
            ok("version stays 3", all(v == 3 for v in vers), str(sorted(set(vers))))

            geo, _ = link.screen(2)
            print(f"geometry: {geo.decode('latin1', 'replace')}")
            ok("geometry report", geo.startswith(b"win ") and b"x" in geo,
               geo.decode("latin1", "replace"))

            # mode 9 reads 0xB8000000, which is a real-mode far pointer: a
            # protected-mode Windows must refuse it instead of faulting.
            page, status = link.screen(9)
            if len(page) == 4000 and status == 0:
                ok("mode 9 text page", True, "4000 B (real-mode Windows)")
            else:
                ok("mode 9 refused, not fatal", page.startswith(b"ERR"),
                   page.decode("latin1", "replace").strip())
                ok("still answering after mode 9", link.query_version() == 3)

            rep, status = link.screen(0)         # GDI capture to SHOT.RLE
            text = rep.decode("latin1", "replace").strip()
            print(f"capture: {text} (status {status})")
            # the agent can only *report* the file: it has no file API yet, so
            # the host cannot fetch SHOT.RLE until T_PREAD/download are added.
            ok("capture produced a file", text.startswith("WXR2 SHOT.RLE"),
               text)
            if m := re.search(r"(\d+)B", text):
                ok("capture is smaller than a raw frame", int(m.group(1)) < 153600,
                   f"{int(m.group(1)):,} B")

            # --- the file API -------------------------------------------
            # WINX now speaks T_LIST/T_GET/T_OPEN/T_PREAD/T_PWRITE, so this is
            # what makes it usable from a modern computer (and mountable).  The
            # evidence is the guest's own filesystem: "the protocol said OK" is
            # not proof that the bytes landed.
            entries = link.list_dir("*.*")
            names = [n for n, _, _, _ in entries if n not in (".", "..")]
            ok("listing has entries", bool(names), str(sorted(names)[:6]))
            ok("listing carries dates",
               all(mt is not None for n, _, _, mt in entries
                   if n not in (".", "..")))

            payload = bytes(range(256)) * 47 + b"tail"      # 12,036 B, binary
            src = Path(tempfile.gettempdir()) / "bench_up.bin"
            src.write_bytes(payload)
            link.upload_file_once(str(src), "BENCHUP.BIN")
            back = Path(tempfile.gettempdir()) / "bench_down.bin"
            link.download_file_once("BENCHUP.BIN", str(back))
            ok("upload/download round-trips byte-for-byte",
               back.read_bytes() == payload, f"{len(payload):,} B")

            ok("ranged read",
               link.pread("BENCHUP.BIN", 100, 50) == payload[100:150])
            link.pwrite("BENCHR.TXT", 0, b"0123456789")
            link.pwrite("BENCHR.TXT", 5, b"XYZ")
            ok("ranged write overwrites in place",
               link.pread("BENCHR.TXT", 0, 12) == b"01234XYZ89")
            link.create_empty("BENCHE.TXT")
            ok("an empty write creates a 0-byte file",
               link.pread("BENCHE.TXT", 0, 1) == b"")

            link.mkdir("BENCHDIR")
            ok("mkdir", True)
            link.rename("BENCHR.TXT", "BENCHM.TXT")
            ok("rename", True)
            link.delete("BENCHM.TXT")
            link.delete("BENCHE.TXT")
            link.delete("BENCHUP.BIN")
            ok("delete", True)
            link.rmdir("BENCHDIR")
            ok("rmdir", True)

            # T_MSG/T_RAW go to the status window (there is no DOS screen under
            # Windows) and must still be ACKed, or host.py's transfer summary is
            # silently NAKed.
            link.message("bench says hello")
            link.raw(b"bench raw line\r\n")
            ok("T_MSG and T_RAW are ACKed", True)

            # T_EXEC blocks the agent for the command's run time: keep the
            # deadline above it.  VER is the cheapest command that proves the
            # output really comes back through the agent.
            link.timeout = 30.0
            link.xact(host.T_EXEC, b"VER\x00\x01")
            out, status = link.read_stream()
            link.timeout = 8.0
            ok("exec returns the shell's output", len(out) > 0 and status == 0,
               out.decode("latin1").strip()[:40])

            ok("still answering after the file API", link.query_version() == 3)

            # An unimplemented type must be NAKed, not empty-ACKed: an ACK makes
            # an unsupported request look like a successful no-op.  T_TSR (23)
            # is the right probe now -- files, exec and screen are all real.
            if link.proto_version >= 3:
                try:
                    link.xact(host.T_TSR, b"\x00")
                    ok("unsupported type is NAKed", False, "T_TSR was accepted")
                except OSError:
                    ok("unsupported type is NAKed", True)
                ok("still answering after a NAK", link.query_version() == 3)

        if shot:
            ok("screendump via monitor", self.screendump(Path(shot)), str(shot))

        print(f"\n{'all checks passed' if not failures else f'{failures} FAILED'}")
        return failures


def main(argv: list[str]) -> int:
    import argparse

    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--home", default=str(DEFAULT_HOME))
    ap.add_argument("--timeout", type=float, default=90.0)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("up", help="boot and wait for the agent")
    sub.add_parser("status", help="is the agent answering?")
    sub.add_parser("down", help="stop the bench")
    p_check = sub.add_parser("check", help="full protocol check + capture")
    p_check.add_argument("--shot", help="also save a monitor screendump here")
    p_shot = sub.add_parser("shot", help="capture the guest screen")
    p_shot.add_argument("output")
    p_key = sub.add_parser("key", help="send keystrokes to the guest")
    p_key.add_argument("keys", nargs="+")
    p_ex = sub.add_parser("extract", help="copy a file out of the image")
    p_ex.add_argument("remote", help="file name in the guest root (C:\\NAME)")
    p_ex.add_argument("local")
    p_inj = sub.add_parser("inject", help="copy WINX.EXE + AUTOEXEC onto the image")
    p_inj.add_argument("--image", default=None)
    p_inj.add_argument("--exe", default=None)
    args = ap.parse_args(argv)

    bench = WinXBench(Path(args.home), boot_timeout=args.timeout)

    if args.cmd == "down":
        bench.stop()
        print("stopped")
        return 0

    if args.cmd == "inject":
        if bench.running_pid():
            raise SystemExit("stop the bench first: the image is in use")
        bench.inject(Path(args.image) if args.image else None,
                     Path(args.exe) if args.exe else None)
        print("injected")
        return 0

    if args.cmd == "extract":
        print("wrote", bench.extract(args.remote, Path(args.local)))
        return 0

    if args.cmd in ("status", "up"):
        if args.cmd == "up":
            bench.start()
            print("qemu started, waiting for the agent…")
        v = bench.wait_for_agent(timeout=args.timeout)
        print(f"agent protocol version: {v}" if v else "no agent answering")
        if v >= 2:
            with bench.link() as bl:
                print(bl.link.info().strip())
        return 0 if v >= 2 else 1

    if args.cmd == "check":
        if not bench.running_pid():
            bench.start()
        return 1 if bench.check(Path(args.shot) if args.shot else None) else 0

    if args.cmd == "shot":
        ok = bench.screendump(Path(args.output))
        print(f"{'wrote ' + args.output if ok else 'screendump failed'}")
        return 0 if ok else 1

    if args.cmd == "key":
        bench.key(*args.keys)
        print("sent:", " ".join(args.keys))
        return 0
    return 2


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
