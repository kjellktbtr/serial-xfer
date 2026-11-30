---
title: Two WINX builds — the serial seam (in/out vs CreateFile)
type: decision
sources:
  - xcserial.h
  - xcserial_native.c
  - xcserial_win32.c
  - winx.c
  - winx32main.c
  - Makefile
  - tools/winx32_wine.py
related:
  - "[[winx-bench]]"
  - "[[xc-windows]]"
  - "[[wire-protocol]]"
  - "[[x86-16bit-cpu]]"
created: 2026-11-30
updated: 2026-11-30
confidence: high
---

# Two WINX builds, one agent

`WINX.EXE` used to hard-code a 16550: `inport()`/`outport()` with `#pragma aux`
producing `in al, dx` / `out dx, al`. That is correct on real hardware and
useless under Wine, where the instructions address the **host's** I/O ports —
LSR, RBR, IIR and MCR all read `0xFF`, and the raw-byte counter climbed at
~31,000 B/s with nothing on the line.

So the port became a seam and the agent is built twice:

| Build | Implementation | Port | Target |
|---|---|---|---|
| `WINX.EXE` (22 KB, NE) | `xcserial_native.c` + `xcfiles_win16.c` | `in`/`out` on the 16550, DOS INT 21h for files | Windows 3.x, real hardware |
| `WINX32.EXE` (179 KB, PE) | `xcserial_win32.c` + `xcfiles_win32.c` | `CreateFile("COM1")`, Win32 handle API for files | Wine, Win32s, NT, 9x |

## Two seams, not one

The port was the first platform seam. The **disk** is the second, added when the
agent learned the file API: Win16 reaches DOS with `_dos_open`/`_dos_findfirst`,
Win32 has no such calls at all. `xcfiles.h` declares a neutral `fx_*` surface and
each build satisfies it (`xcfiles_win16.c`, `xcfiles_win32.c`), so `winx.c`
contains no file `#ifdef` either. Full detail in [[winx-file-api]].

## The seam (`xcserial.h`)

Four functions — `port_open()`, `port_open_named()`, `port_describe()`,
`port_flush()` — plus `inport()`/`outport()` and `port_now()`.

The **only** reason `inport()`/`outport()` are in the header rather than in
`xcserial_native.c` is that a `#pragma aux` turns calls into instructions within
the *same translation unit* only. Declared in the platform file, `winx.c` emits
an external reference to a function with no body (measured: `inport_ is an
undefined reference`). The native build therefore compiles with
`-dXC_UART_NATIVE` and gets the two instructions inline everywhere.

`xcserial_win32.c` implements the same two functions over a handle and keeps a
16550-shaped view, because that is what the agent's UART code speaks:

| Access | Meaning in the 32-bit build |
|---|---|
| `outport(base+0, b)` | queue `b` for `WriteFile` |
| `inport(base+5)` | LSR: bit 5 set while the queue has room, bit 0 set while a byte is pending |
| `inport(base+0)` | next received byte (0 when idle) |
| `inport(base+6)` | MSR: `CTS\|DSR\|DCD`, since a pty has no modem lines |
| writes to divisor/LCR/FCR/MCR/IER | ignored — real Win32 calls in `port_open()` |

That keeps `winx.c` with one copy of the framing, packets, streams, capture and
status window, and no `#ifdef` around its UART code.

## The four remaining `#ifdef WINX_WIN32` spots

Each is a real 16/32-bit API difference, not a port concern:

- `WINX_PMODE` — `GetWinFlags() & WF_PMODE` is Win16-only. A Win32 program is
  always protected mode, so mode 9 (the B800 text page) is always refused.
- `WINX_WNDPROC` — Win16 wants `long FAR PASCAL _export`; Win32 wants
  `long WINAPI`.
- `SetTimer`'s return: `HANDLE` (Win16) vs `UINT_PTR` (Win32).
- the clock: `_dos_getdate`/`_dos_gettime` vs `GetLocalTime` (moved into the
  seam as `port_now()`).

## Why not the Win16 COMM API

Measured under Wine 11.22 with COM1 mapped to a pty:

```text
OpenComm("COM1")       -> 0     valid id
WriteComm(id, s, 16)   -> 16    bytes do reach the host
ReadComm(id, buf, 32)  -> BLOCKS until all 32 bytes arrive
GetCommError(id, &cs)  -> BLOCKS whenever the receive queue is empty
```

A cooperative agent may never wait on the line — it polls from the Windows
message loop so the rest of the system keeps running — and Win16 has no
non-blocking read and no safe queue-length query. The DOS character-device route
fails identically: `INT 21h AX=4406h` ("is a character ready?") answers `6` =
ready even on an empty queue, and the following `AH=3Fh` read then blocks for
the full count.

`CreateFile("COM1")` with

```c
ReadIntervalTimeout         = MAXDWORD;
ReadTotalTimeoutMultiplier  = 0;
ReadTotalTimeoutConstant    = 0;
```

returns 0 bytes at once on an empty queue and the data as soon as it arrives —
measured both directions.

## Building

```bash
make WINX.EXE     # Win16, Open Watcom wcl -bt=windows -dXC_UART_NATIVE
make winx32       # Win32, i686-w64-mingw32-gcc -mwindows -DWINX_WIN32
```

The 32-bit build is **MinGW, not Open Watcom**. Watcom's `wlink` has no `nt_win`
system name, `-l=nt` links a console start-up (two starting addresses from
`clib3r.lib`), and a hand-written `wlink` command loses the start-up objects
that supply `main()` and `__STK`. MinGW does it in one command and is installed.

`winx32main.c` supplies `main()` and calls `WinMain` — winx.c defines `WinMain`
for both builds, so no `#ifdef` is needed for the entry point.

## Verifying

```bash
python3 tools/winx_bench.py check    # Win16 build, WfWg 3.11 in QEMU, 12 checks
python3 tools/winx32_wine.py check   # Win32 build, Wine, 11 checks
```

Both drive the same `host.py`. The Wine bench starts in ~1 s instead of a full
Windows boot, so it is the one to use while changing protocol code.

## Gotchas (both cost a run)

1. **The `dosdevices/com1` symlink is not the mapping.** Wine rewrote it back to
   `/dev/ttyS0` between runs; the run looked dead while the agent's own log said
   `CreateFile` succeeded — it had opened the machine's real serial port. The
   registry key `HKLM\Software\Wine\Ports\COM1` holds, so the bench sets that.
2. **`wineserver -k` can leave the agent running.** A stale `WINX32.EXE` kept
   answering every request (its `WINX.DAT` said "idle for 236 s") while a fresh
   instance failed to open the port. The bench kills by exe name first.
3. **A pty does not deliver one frame at a time.** `read_until(b"\x00")` can
   return the ACK plus the first bytes of the next frame; `host._read_frame()`
   then sees a buffer that does not end in the delimiter and reports
   "timeout/garbage while reading an agent stream". The bench's transport keeps a
   read buffer.

## A Win16 EXE must fit in one DGROUP segment

The Win16 build carries a constraint the Win32 one does not, and it is the one
that decides whether the agent starts at all on the machine it was written for.

A Win16 application's **near data is a single segment** (`DGROUP`). Windows must
allocate that whole segment, plus the stack, before it runs a single instruction.
If it cannot, it refuses to start the application and shows

> Insufficient memory to run this application; close one or more Windows
> applications and try again.

which reads like "the machine is out of RAM" but is really "this EXE wants more
*contiguous near data* than is free". Measured on the Pocket8086 (Windows 3.00
real mode, 1 MB):

| `WINX.EXE` | `Memory size:` from the map | Starts? |
|---|---|---|
| 50f66e4 (11,730 B) | 50,021 B | yes |
| a7dc395 (22,670 B, whole file API) | 69,707 B | **no — the dialog** |
| DGROUP fix (23,076 B) | **44,427 B** | expected yes |

The file API added 19,686 bytes of DGROUP, and 17,428 of them were one static:
`bandbuf`, the capture band buffer, sized `SHOT_HDR + SHOT_SRC_MAX *
SHOT_BAND_ROWS + 1024` = 20 + 4096x4 + 1024 for the widest **24 bpp** row any
bench produces. On the Pocket — 640x480 at **4 bpp** — a band needs a few
hundred bytes.

### The rule

**Check `Memory size:` after adding any static array.**

```bash
# the map is what the loader will honour; the map file is the only place it says so
wcl ... -fm=winx.map ... && grep "Memory size" winx.map
```

`-fm=` is not part of the normal build; add it when the number might have moved.

### What the fix looks like

- `bandbuf` and `execbuf` (8 KB, `T_EXEC` capture) come from the **global heap**
  (`GlobalAlloc`/`GlobalLock`) — far memory, outside DGROUP. The band buffer is
  allocated per capture and freed on every exit path, including the failure ones.
- `GetDIBits()` already wants a far pointer, so moving `bandbuf` changed nothing
  about the capture code's shape.
- `T_EXEC` stages through the existing near `fbuf` chunk buffer, because
  `fx_read()` takes a near pointer in a small-model build.

### The trap that makes this dangerous

`rowbuf`/`pbbuf`/`palbuf` (4,928 B) were moved to the heap too, and that is
**wrong**: `pb_pack()` takes `const unsigned char *` (near). Watcom accepts a far
argument for a near parameter **without a warning**, generates code that reads
the wrong segment, and the capture silently produces garbage. The declaration
alone is not the seam — the *prototype* is. They are back to near statics.

Same class of bug as `near strlen()` on a far pointer (`status_line()` returns a
length instead of measuring one, for exactly this reason).
