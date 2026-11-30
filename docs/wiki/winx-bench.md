---
title: The QEMU Windows bench (tools/winx_bench.py)
type: tool
sources:
  - tools/winx_bench.py
  - windows/indydesk/qemu/system-adv.qcow2
related:
  - "[[winx-two-builds]]"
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

## Wine: now a real protocol bench (WINX32.EXE)

`tools/winx32_wine.py` (driven by `tools/winx32_wine.sh`) runs the **Win32 build**
under Wine with COM1 on a pty and runs the same checks as this QEMU bench:
`python3 tools/winx32_wine.py check` → 11/11 in about 20 s, against ~90 s for a
QEMU boot. That is the cycle to use while changing protocol code.

`tools/winx_wine.sh` still exists and still runs `WINX.EXE` for **display only**:
that build drives the UART with raw `in`/`out`, which under Wine hit the host's
I/O ports, so `T_VERSION` never gets an answer (measured: `version: 0`).

### Why a second executable, and not this one

`HKLM\Software\Wine\Ports` maps `COM1` to any Unix device path and that does
work (`COM1 REG_SZ /tmp/wt2/ttyW` is accepted), and Wine traps privileged
`in`/`out` so a Win16 program does not fault — but the emulated 16550 is **not
attached** to that device. Measured with a Win16 program polling the same
registers `rx_poll()` does:

```text
LSR single read: 0xFF      RBR single read: 0xFF
IIR: 0xFF                  MCR after write 0x0B: 0xFF
THRE(0x20) 1   DR(0x01) 1
```

Every read returns `0xFF`, including a register that had just been written
(`in` never reads back `out`). With `DR` permanently set, `rx_poll()` "sees" a
byte on every poll: the `raw` counter rose from 208 384 to 489 472 in nine
seconds (**≈31 000 bytes/s of pure garbage**) on an idle pty.

The Win16 COMM API does not close the gap either — `OpenComm`/`WriteComm` work
under Wine, but `ReadComm` blocks until the full count arrives and
`GetCommError` blocks whenever the queue is empty, and a cooperative agent may
never wait on the line. The DOS route fails the same way.

`CreateFile("COM1")` + `COMMTIMEOUTS` does work, and Win16 has no `CreateFile`,
so it is a second executable: **WINX32.EXE**. Full detail in
[[winx-two-builds]].

## Can Wine give COM1 a virtual port, like QEMU does?

**No — not for this agent.** Wine does have both halves of the feature, but they
do not meet:

- `HKLM\Software\Wine\Ports` maps `COM1` to any Unix device path, and that
  works: `COM1 REG_SZ /tmp/wt2/ttyW` is accepted and applied.
- Wine also traps privileged `in`/`out` so a DOS/Win16 program does not fault —
  but the emulated 16550 is **not attached** to that device.

Measured directly with a Win16 program that polls the same registers `rx_poll()`
does:

```text
LSR single read: 0xFF      RBR single read: 0xFF
IIR: 0xFF                  MCR after write 0x0B: 0xFF
THRE(0x20) 1   DR(0x01) 1
```

Every read returns `0xFF`, including a register that had just been written
(`in` never reads back `out`). With `DR` permanently set, `rx_poll()` "sees" a
byte on every poll and consumes one constantly: the agent's `raw` counter rose
from 208 384 to 489 472 in nine seconds (**≈31 000 bytes/s of pure garbage**)
while a PTY was idle, and writing bytes into that PTY changed nothing about the
rate. Real 16550 emulation would have shown `raw` flat while idle and a jump
when data actually arrived.

So on Wine the window and the whole protocol stack above the UART work, but the
wire does not: `T_VERSION` gets no meaningful answer. Debugging a protocol
problem there would be misleading. (Windows' own port API — `CreateFile("COM1")` and
`WriteFile`/`ReadFile` — *is* routed by Wine; turning `inport()`/`outport()`
into a compile-time choice is the fix, tracked in `improvements.md`.)

**And it cannot be shared with the real target.** `CreateFile` is Win32; Win16
has only `OpenFile` and the COMM.DRV API, and neither opens the port. Measured
on WfWg 3.11: `OpenFile("COM1", OF_READWRITE)` returns `HFILE_ERROR (-1)` and
`OpenComm("COM1", ...)` returns `-4` (device not present). That is *why* this
agent talks to the UART with raw `in`/`out`, and it means a `winapi` build
would be a Wine-only convenience — never a replacement for the 8086 path.

Two things the Wine run taught that a screenshot alone cannot:

- **`WINX.DAT`.** The agent rewrites this file every second with exactly the
  lines it draws. On a Pocket8086 with no monitor that file is the only way to
  read the status, and during development it is the oracle: text in the file vs
  text on screen tells you immediately whether a problem is in the model or in
  the rendering.
- **Wine's `GetVersion()` is not 3.0.** It reports 0x0395, so the window said
  "Win 3.95"; that is Wine telling the truth about itself, not a bug.

## `check` — what it verifies

`python3 tools/winx_bench.py check` asserts, and passes all of:

| check | result |
|---|---|
| `T_INFO` banner | `WINX 1.0 win16 COM1 57600 baud proto 3 win3.0 pumped` |
| 8 consecutive `T_VERSION` | version stays 3, 0–3 ms each |
| `T_SCREEN` mode 2 geometry | `win 1280x800 24bp` |
| `T_SCREEN` mode 9 | refused (`ERR mode 9 needs real-mode Windows`), agent still alive |
| `T_SCREEN` mode 0 capture | `WXR2 SHOT.RLE 23395B`, i.e. 43.8:1 for the whole 1280x800 desktop |
| unknown type | NAKed, not empty-ACKed, agent still alive |

`tools/winx_bench.py extract SHOT.RLE SHOT.RLE` copies the capture out of the
image (bench stopped), and `python3 winx_screen.py SHOT.RLE shot.png` renders
it: Program Manager, the agent window and the grey desktop, pixel for pixel.

## The status window

The window shows build, port, connection, activity and counters, and `T_INFO`
returns the same seven lines so a host can read it without a monitor. Its three
bugs were all rendering, and all invisible in a screenshot until compared with
`WINX.DAT`:

1. **`SelectObject(hdc, GetStockObject(SYSTEM_FIXED_FONT))` breaks the DC.** A
   three-line test program showed it: with the default DC font
   `GetTextMetrics` reports `h = 16` and `TextOut` is correct; after selecting
   the stock fixed font the height comes back **-23** and every string — even a
   plain literal — is drawn as unrelated glyphs. The window now keeps the DC's
   own font.
2. **A shortened line left the previous text behind.** `WM_ERASEBKGND` was
   suppressed on the assumption that the paint code covers every pixel; it does
   not. The paint handler now fills the client rect first.
3. **`strlen()` on a far pointer in a large-model build.** The length came back
   too large, so stray glyphs appeared after the end of the longest lines.
   `status_line()` now returns its own length instead.

## Bugs the bench found (all fixed in `winx.c`)

1. **`T_SCREEN` mode 9 crashed the agent.** `0xB8000000` is a real-mode far
   pointer; in protected mode that selector is invalid, so reading video memory
   is a general-protection fault, which Windows reports as "An error has
   occurred in your application". Now `GetWinFlags() & WF_PMODE` refuses with a
   message instead. Only a real-mode Windows (3.0 on the 8086) can honour it.
2. **ACK/request type collision.** `T_ACK` is `0x10` = 16 = `T_VERSION`, and
   `T_NAK` is `0x11` = 17 = `T_INFO`. The agent treated the host's ACK of a DATA
   packet as a version request and answered it, shifting the sequence numbers so
   the host stopped matching (seen as `no ACK for packet type 21 seq 11`). Fixed
   by disambiguating on direction: while a stream is in flight an empty
   0x10/0x11 packet can only be the host's reply.
3. **Streams were truncated at 632 bytes.** `send_stream()` queued every packet
   at once and `tx_byte()` silently drops on overflow, so the 4000-byte text
   page lost its tail. Replaced with a paced state machine that sends one packet
   per host ACK (the same stop-and-wait XC.COM gets from
   `send_packet_wait_far()`), plus a 3 s abandon so a lost host cannot latch it.
4. **A long capture outlived the host's read deadline.** GDI needs seconds per
   band and `host.py` allows ~8 s per frame, so the host declared the link dead.
   The capture now sends a zero-length DATA keepalive per band: the host ACKs it,
   adds nothing to the payload and restarts its deadline.
5. **Never ask GDI for a depth the device does not use.** Forcing 8 bpp with a
   supplied colour table gave the right shapes in nonsense colours (GDI maps
   through its own table); asking for 16 bpp made `GetDIBits` fail; capturing
   "native 8 bpp" of a 24 bpp screen preserved per-pixel noise and produced a
   2 MB file. The working rule: capture at the device's own depth, and if that
   is >8 bpp, quantise 24-bit BGR to a 3-3-2 index with our own palette (keeps
   a flat desktop one index, so PackBits still wins: 150,080 → 23,395 B).
6. `biHeight` must always describe the whole bitmap even when one band is
   requested, or `GetDIBits` fails.
