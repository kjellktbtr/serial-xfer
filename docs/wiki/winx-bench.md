---
title: The QEMU Windows bench (tools/winx_bench.py)
type: tool
sources:
  - tools/winx_bench.py
  - windows/indydesk/qemu/system-adv.qcow2
related:
  - "[[xc-windows]]"
  - "[[screen-capture]]"
  - "[[host-tool]]"
created: 2026-11-30
updated: 2026-11-30
confidence: high
---

# The QEMU Windows bench

Testing `WINX.EXE` on the Pocket8086 is a **one-shot**: a wedged agent means
asking a human to power-cycle a real 8086 that may not even be switched on. So
there is a disposable Windows machine instead.

```
python3 tools/winx_bench.py up            # boot and wait for the agent
python3 tools/winx_bench.py check         # full protocol check + capture
python3 tools/winx_bench.py status        # is it answering?
python3 tools/winx_bench.py shot out.png  # guest screen via the monitor
python3 tools/winx_bench.py key ret       # keyboard into the guest
python3 tools/winx_bench.py inject        # re-copy WINX.EXE + AUTOEXEC.BAT
python3 tools/winx_bench.py down          # stop it
```

As a library:

```python
from pathlib import Path
from winx_bench import WinXBench        # tools/ is on sys.path

bench = WinXBench().up()                # or WinXBench(Path("~/winx-bench"))
with bench.link() as bl:                # a *fresh*, live host.Link each time
    print(bl.info())
```

## What it is

A copy of the existing `~/windows/indydesk/qemu/system-adv.qcow2` — bootable
DOS + Windows for Workgroups 3.11 — with `WINX.EXE` copied in and an
`AUTOEXEC.BAT` that ends in `WIN C:\WINX.EXE`. QEMU runs headless with KVM,
`-cpu 486`, and:

| device | how |
|---|---|
| COM1 | `-serial unix:…/serial.sock,server,nowait` — what `host.py` talks to |
| screen | `-display none` + the monitor's `screendump` (HMP over `mon.sock`) |
| keyboard | the monitor's `sendkey` |
| reset | `kill` + `up` (~25 s) |

WfWg 3.11 runs in 386 enhanced mode, so it also exercises the harder
preemptive-scheduling case; the Pocket8086 runs Windows 3.0 in real mode.

## Gotchas (each one cost an evening)

1. **`settimeout()` before `connect()` breaks a Unix socket.** A socket with a
   timeout is non-blocking, so `connect()` raises `BlockingIOError` instead of
   waiting for the accept. QEMU's `-serial unix:…,server=on` has a **backlog of
   1**, so that half-open attempt can occupy the only slot: the next connection
   succeeds, receives nothing, and the agent looks dead (zero replies, version
   0). `_connect()` connects blocking, then sets the timeout.
2. **Never reuse a `Link`.** `wait_for_agent()` used to return a Link whose
   socket it had already closed, so the next call read garbage and reported
   version 0 immediately after a successful version 3. `link()` hands out a new
   connection (a context manager) every time.
3. **CRLF is not optional** in `AUTOEXEC.BAT`. `sudo tee` writes LF and DOS then
   executes the whole file as one line — nothing starts, silently. `inject`
   verifies with `file` ("... with CRLF line terminators").
4. **`sendkey ret`**, not `enter`. And WfWg opens a modal *"network was not
   started"* dialog (SYSTEM.INI says `netcard=ne2000.dos` while QEMU has no NIC)
   that steals the foreground, so `WINX.EXE` never runs. `wait_for_agent()`
   presses `ret` every third attempt to clear it.
5. **`pkill -f winx.qcow2` kills your own script** when the pattern appears in
   its command line. `down` asks the monitor to `quit` first, and only then uses
   a bracketed pattern (`[w]inx.qcow2`) that cannot match itself.
6. **One QEMU per image.** A second one dies with "Failed to get write lock" and
   never creates the sockets. `running_pid()` reads the pidfile and falls back
   to `ss -xlp` on the monitor socket, so a hand-started bench is reused rather
   than duplicated.
7. **Editing the image needs root**: `sudo modprobe nbd`, `sudo qemu-nbd -c
   /dev/nbd0 IMG`, mount `nbd0p1`, and unmount before `qemu-nbd -d`.
8. Never write `SYSTEM.INI` with Python `read_text`/`write_text` — it dropped
   `[386Enh]` and Windows refused to start. `sed -i` is byte-safe.

## What it found

- `T_VERSION`, `T_INFO` and `T_SCREEN` mode 2 work: `info` reports
  `WINX 1.0 win16 COM1 57600 baud proto 3 win3.0 pumped`, and version queries
  answer in 1–2 ms (so the 40 ms observed on the Pocket8086 is the 8086, not
  the message pump).
- `T_SCREEN` mode 0 **crashes** `WINX.EXE` here: an "An error has occurred in
  your application" dialog appears and the agent stops answering. The guest's
  console is 1280x800 at **24 bpp** (`geometry: win 1280x800 24bp`), i.e. 3.8 MB
  for a `CreateCompatibleBitmap` + DIB — the capture must be capped or the
  desktop lowered to 16 colours. See [[screen-capture]].
