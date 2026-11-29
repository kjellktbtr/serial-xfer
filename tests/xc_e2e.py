#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""End-to-end test of XC.COM under DOSBox-X (cputype=8086_prefetch).

Boots the C agent with COM1 on a TCP nullmodem, drives it with host.py's Link
and checks every protocol-v2 feature: files, trees, ranged I/O, exec, screen
capture and sector imaging.  Prints a transcript; exit status 1 on any failure.

    uv run --extra dev python tests/xc_e2e.py [--port 4561] [--keep]
"""

from __future__ import annotations

import argparse
import os
import shutil
import sys
import tempfile
import time
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(HERE))
from xc_harness import XcDosbox  # noqa: E402

import host  # noqa: E402
import screen as screenmod  # noqa: E402

FDBOOT = Path("/home/kjell/dos/alleycat/qemu/dos-base.img")

results: list[tuple[str, bool, str]] = []


def check(name: str, ok: bool, detail: str = "") -> bool:
    results.append((name, ok, detail))
    print(f"  {'PASS' if ok else 'FAIL'}  {name}" + (f"  ({detail})" if detail else ""))
    return ok


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=4561)
    ap.add_argument("--keep", action="store_true", help="keep the work directory")
    ap.add_argument("--report", default=str(
        ROOT / "docs" / "outputs" / f"xc-e2e-{time.strftime('%Y-%m-%d')}.txt"))
    args = ap.parse_args()

    work = Path(tempfile.mkdtemp(prefix="xc-e2e-"))
    shutil.copy(ROOT / "XC.COM", work / "XC.COM")
    shutil.copy(ROOT / "XFER.COM", work / "XFER.COM")
    (work / "SRC").mkdir()
    (work / "README.TXT").write_bytes(b"serial-xfer test file\r\n" * 40)
    payload = os.urandom(5000)          # binary, embedded NULs, >1 packet
    (work / "BIN.DAT").write_bytes(payload)

    extra = []
    if FDBOOT.exists():
        extra.append(f"imgmount a {FDBOOT} -t floppy")

    failures = 0
    with XcDosbox(work, port=args.port, extra_autoexec=extra) as xc:
        link = xc.link

        print("== agent identity ==")
        check("agent speaks protocol v2 or newer", link.query_version() >= 2,
              f"got {link.proto_version}")
        banner = link.info()
        check("info banner mentions XC and a protocol version",
              "XC" in banner and "proto " in banner, banner)

        print("== file transfer ==")
        rep = host.TransferReport()
        local_up = work / "SRC" / "BIN.DAT"
        local_up.parent.mkdir(exist_ok=True)
        local_up.write_bytes(payload)
        link.upload_file(work / "README.TXT", "A_README.TXT", rep)
        link.upload_file(local_up, "SRC\\BIN.DAT", rep)
        got = link.pread("SRC\\BIN.DAT", 0, len(payload))
        check("upload + whole-file CRC-32", got == payload,
              f"{len(got)} of {len(payload)} bytes")

        dl = work / "DOWNLOAD.BIN"
        link.download_file("SRC\\BIN.DAT", dl, rep)
        check("download round-trip is byte-identical",
              dl.read_bytes() == payload,
              f"crc {zlib.crc32(dl.read_bytes()):08x} vs {zlib.crc32(payload):08x}")

        print("== directory listing ==")
        listing = link.list_dir("*.*")
        names = [n for n, _, _, _ in listing]
        check("dir lists uploaded files",
              "A_README.TXT" in names and "SRC" in names, ", ".join(names[:8]))
        check("dir carries dates", all(mt is not None for _, _, _, mt in listing))
        sub = [n for n, a, _, _ in link.list_dir("SRC\\*.*") if a & 0x10 or True]
        check("subdirectory listing", any(n.upper().startswith("BIN") for n in sub),
              ", ".join(sub))

        print("== ranged I/O, mkdir, rename, delete ==")
        link.pwrite("RANGED.TXT", 0, b"0123456789")
        link.pwrite("RANGED.TXT", 5, b"XYZ")
        check("pwrite overwrites in place",
              link.pread("RANGED.TXT", 0, 10) == b"01234XYZ89",
              repr(link.pread("RANGED.TXT", 0, 10)))
        check("pread past EOF returns nothing", link.pread("RANGED.TXT", 100, 10) == b"")
        link.create_empty("EMPTY.TXT")
        check("create_empty makes a 0-byte file", link.pread("EMPTY.TXT", 0, 1) == b"")
        link.mkdir("NEWDIR")
        check("mkdir", any(n == "NEWDIR" for n, _, _, _ in link.list_dir("*.*")))
        link.rename("RANGED.TXT", "MOVED.TXT")
        check("rename", any(n == "MOVED.TXT" for n, _, _, _ in link.list_dir("*.*")))
        link.delete("MOVED.TXT")
        link.delete("EMPTY.TXT")
        left = [n for n, _, _, _ in link.list_dir("*.*")]
        check("delete", "MOVED.TXT" not in left and "EMPTY.TXT" not in left)

        print("== exec ==")
        out, st = link.exec("VER")
        check("exec VER returns the DOS version",
              b"MS-DOS" in out.upper() or b"DOS" in out.upper(),
              out.decode("latin1").strip()[:60])
        out, st = link.exec("DIR")
        check("exec DIR output", b"Directory of" in out, f"{len(out)} bytes")
        out, st = link.exec("ECHO HI")
        check("exec ECHO exit code 0", st == 0 and b"HI" in out, repr(out))
        out, st = link.exec("NOPE")
        # DOS itself returns 0 for "unknown command" (the shell only sets
        # ERRORLEVEL for programs it actually ran), so the error text is the
        # observable result here -- documented in docs/wiki/xc-exec.md.
        check("exec of a missing command reports the shell error",
              b"Bad command" in out or b"bad command" in out.lower(),
              f"exit={st} out={out.decode('latin1').strip()[:40]!r}")
        big = work / "BIG.TXT"
        big.write_bytes(b"".join(b"line %04d of the big exec test\r\n" % i
                                 for i in range(800)))
        link.upload_file(big, "BIG.TXT", rep)
        out, st = link.exec("TYPE BIG.TXT")
        check("exec TYPE of a ~24 KB file", len(out) > 20000,
              f"{len(out)} bytes captured")
        out, st = link.exec("COPY /B BIG.TXT C:\\COPY.TXT")
        got = link.pread("COPY.TXT", 0, 40)
        check("exec can write files on the target",
              got == big.read_bytes()[:40], repr(got[:20]))
        left = [n for n, _, _, _ in link.list_dir("*.*")]
        check("no XC$$.TMP left behind", "XC$$.TMP" not in left)

        print("== screen capture ==")
        # exec output goes to a file, so --echo is what puts it on the screen.
        # A short file (not DIR, whose 25+ lines scroll the first ones away) so
        # the whole echoed output is still visible in the captured page.
        (work / "MARK.TXT").write_bytes(
            b"SCREEN-CAPTURE-MARKER line 1\r\nline 2\r\nline 3\r\n")
        link.upload_file(work / "MARK.TXT", "MARK.TXT", rep)
        link.exec("CLS", 1)
        link.exec("TYPE MARK.TXT", 1)
        raw, _ = link.screen(0)
        check("screen capture is 4000 bytes", len(raw) == 4000, f"{len(raw)} bytes")
        text = screenmod.to_text(raw)
        upper = text.upper()
        # the DIR listing scrolls, so its footer ("N File(s)") proves it reached
        # the screen; the echoed marker proves exec --echo works too.
        check("screen capture shows the echoed command output",
              "SCREEN-CAPTURE-MARKER" in upper and "LINE 3" in upper,
              [ln.strip() for ln in text.splitlines() if ln.strip()][:3])
        png = ROOT / "docs" / "outputs" / "xc-screen.png"
        png.parent.mkdir(parents=True, exist_ok=True)
        screenmod.to_png(raw, png)
        check("screen rendered to PNG", png.exists() and png.stat().st_size > 2000,
              str(png))

        bios, _ = link.screen(1, 0x0040, 0, 16)
        check("memory dump reads the BIOS data area",
              len(bios) == 16 and bios[0] == 0xF8 and bios[1] == 0x03,
              bios.hex() if isinstance(bios, bytes) else "")
        rep_, _ = link.screen(2)
        check("geometry report", b"m03 80x25" in rep_, rep_.decode("latin1"))

        print("== sector imaging ==")
        if FDBOOT.exists():
            src = FDBOOT.read_bytes()
            img = link.sector(0, 0, 8)
            check("first 8 sectors match the floppy image", img == src[:8 * 512],
                  f"{len(img)} bytes")
            boot = img[:512]
            check("boot sector signature", boot[510:512] == b"\x55\xaa",
                  boot[510:512].hex())
            got = link.sector(0, 2870, 10)
            check("last sectors of the image match", got == src[2870 * 512:2880 * 512],
                  f"{len(got)} bytes")
        else:
            check("floppy image available", False, str(FDBOOT))

        print("== resident mode ==")
        st, desc = link.tsr(0)
        check("tsr status reports not resident", "resident=0" in desc, desc)
        st, desc = link.tsr(1)
        check("agent explains that /R is needed at the prompt",
              st == 2 and "/R" in desc, desc)
        st, desc = link.tsr(0)
        check("tsr status still reports not resident", "resident=0" in desc, desc)

        print("== quit ==")
        link.quit()

    keep = args.keep
    if not keep:
        shutil.rmtree(work, ignore_errors=True)

    fails = [r for r in results if not r[1]]
    lines = [f"serial-xfer XC.COM e2e — {time.strftime('%Y-%m-%d %H:%M')}",
             f"agent: {ROOT / 'XC.COM'} ({os.path.getsize(ROOT / 'XC.COM')} bytes)",
             "emulator: dosbox-x, cputype=8086_prefetch, COM1 nullmodem tcp",
             ""]
    lines += [f"{'PASS' if ok else 'FAIL'}  {name}" + (f"  ({d})" if d else "")
              for name, ok, d in results]
    lines += ["", f"{len(results) - len(fails)} passed, {len(fails)} failed"]
    report = Path(args.report)
    report.parent.mkdir(parents=True, exist_ok=True)
    report.write_text("\n".join(lines) + "\n")
    print(f"\n{len(results) - len(fails)} passed, {len(fails)} failed — {report}")
    return 1 if fails else 0


if __name__ == "__main__":
    raise SystemExit(main())
