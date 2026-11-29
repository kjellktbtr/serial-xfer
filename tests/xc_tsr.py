#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Resident-mode test for XC.COM under DOSBox-X.

Resident mode is **not supported** in v1 (see docs/wiki/xc-tsr.md: Watcom's
tiny-model _interrupt prologue loads DS with segment 0 for a .COM, so a timer
hook written in C with this toolchain cannot work). This test pins down what
must hold in that state:

  1. `XC /R` refuses with a clear message and does **not** wedge the machine
     (DOS keeps running: the next command still executes)
  2. the foreground agent then still works normally over the serial link
  3. `tsr --status` reports "not resident"; `tsr --install` explains that /R is
     the only way in and that it is unsupported here
  4. T_VERSION/INFO/DIR keep working after the refusal, i.e. nothing was
     installed behind our back

    uv run --extra dev python tests/xc_tsr.py [--port 4602]
"""

from __future__ import annotations

import argparse
import os
import shutil
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(HERE))
from xc_harness import XcDosbox  # noqa: E402

import host  # noqa: E402

results: list[tuple[str, bool, str]] = []


def check(name: str, ok: bool, detail: str = "") -> bool:
    results.append((name, ok, detail))
    print(f"  {'PASS' if ok else 'FAIL'}  {name}" + (f"  ({detail})" if detail else ""))
    return ok


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=4602)
    ap.add_argument("--report", default=str(
        ROOT / "docs" / "outputs" / f"xc-tsr-{time.strftime('%Y-%m-%d')}.txt"))
    args = ap.parse_args()

    work = Path(tempfile.mkdtemp(prefix="xc-tsr-"))
    shutil.copy(ROOT / "XC.COM", work / "XC.COM")
    payload = os.urandom(1536)
    (work / "TSRDAT.BIN").write_bytes(payload)

    # `XC /R` first (it must refuse), then the foreground agent for the rest.
    with XcDosbox(work, port=args.port,
                  agent="XC.COM /R > R.TXT\r\nXC.COM 9600 1",
                  boot_wait=12.0) as xc:
        link = xc.link

        print("== /R refuses instead of wedging the machine ==")
        txt = (work / "R.TXT")
        refused = False
        for _ in range(10):
            if txt.exists() and txt.stat().st_size:
                refused = True
                break
            time.sleep(1)
        body = txt.read_text(errors="replace") if txt.exists() else ""
        check("XC /R wrote a refusal", refused and "not supported" in body.lower(),
              body.strip().splitlines()[0] if body else "(no output)")
        check("the refusal points at docs/wiki/xc-tsr.md",
              "xc-tsr" in body, body.strip()[:80])

        print("== DOS kept running ==")
        out, _st = link.exec("DIR TSRDAT.BIN")
        check("a command after the refusal still runs", b"TSRDAT" in out,
              out.decode("latin1").strip()[:50])

        print("== the foreground agent is unaffected ==")
        check("protocol version is still v2+", link.query_version() >= 2,
              f"v{link.proto_version}")
        banner = link.info()
        check("info reports a foreground agent", "rc=fg" in banner, banner)
        rep = host.TransferReport()
        link.upload_file(work / "TSRDAT.BIN", "TSRDAT.BIN", rep)
        check("upload works", link.pread("TSRDAT.BIN", 0, len(payload)) == payload,
              f"{len(payload)} bytes")
        out, _st = link.exec("MEM")
        check("exec works", b"conventional" in out.lower() or len(out) > 20,
              out.decode("latin1").splitlines()[0][:40] if out else "")

        print("== host-side tsr verbs ==")
        st, desc = link.tsr(0)
        check("tsr --status: not resident", "resident=0" in desc, desc)
        st, desc = link.tsr(1)
        check("tsr --install explains /R (and that it is unsupported)",
              st == 2 and "/R" in desc, desc)
        st, desc = link.tsr(2)
        check("tsr --unload on nothing resident is harmless",
              st == 1 or "not resident" in desc, f"st={st} {desc}")
        check("still alive after the tsr verbs", link.query_version() >= 2)

    shutil.rmtree(work, ignore_errors=True)

    fails = [r for r in results if not r[1]]
    lines = [f"XC.COM resident-mode test — {time.strftime('%Y-%m-%d %H:%M')}",
             "residency is NOT supported in v1 (docs/wiki/xc-tsr.md); this run",
             "verifies the refusal path leaves the machine and agent healthy.", ""]
    lines += [f"{'PASS' if ok else 'FAIL'}  {n}" + (f"  ({d})" if d else "")
              for n, ok, d in results]
    lines += ["", f"{len(results) - len(fails)} passed, {len(fails)} failed"]
    rep_path = Path(args.report)
    rep_path.parent.mkdir(parents=True, exist_ok=True)
    rep_path.write_text("\n".join(lines) + "\n")
    print(f"\n{len(results) - len(fails)} passed, {len(fails)} failed — {rep_path}")
    return 1 if fails else 0


if __name__ == "__main__":
    raise SystemExit(main())
