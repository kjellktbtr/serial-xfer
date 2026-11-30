# serial-xfer project changelog

Append a dated entry per feature/fix.  Format: `## YYYY-MM-DD HH:MM — <summary>`

---

## 2026-07-01 12:00 — Initial project commit

Implemented XFER.COM (hand-written NASM 8086 DOS agent, ~2.4 KB), host.py
(upload/download/dir/mount tools), mountfs.py (FUSE filesystem), test_com.py
(emulator-free regression suite using Unicorn), PROTOCOL.md (wire spec),
dosbox-xfer.conf + run_dosbox.sh (DOSBox test path).

## 2026-07-01 12:30 — CLI args for baud rate and COM port

Added `parse_args` to `xfercom.asm`: `XFER [baud [com]]` syntax lets you select
baud rate and COM port (1–4) at runtime without recompiling.  Updated README.md
with the baud-rate table and tested values on the IBM 5155.

## 2026-07-01 — Tkinter GUI for mountfs.py

Running `python mountfs.py` with no arguments now opens a small control panel
instead of printing a usage error.  New `mountgui.py` provides:
- Editable comboboxes for serial port (auto-detected from pyserial), baud rate
  (2400–115200 with a custom entry option), remote root (default `C:\`), and
  mount target (directory picker on Linux/macOS; drive-letter combobox on Windows).
- Mount / Unmount button (toggle) and Close button; graceful unmount on close.
- Color-coded status label (green = OK, amber = NAK/no-reply retrying, red = error)
  with live transfer speed (KB/s) derived from a rolling 2-second byte-rate window.
- `host.Link` gained an optional `observer(event, message)` callback (4 new event
  emits in `xact`: `"ack"`, `"nak"`, `"timeout"`, `"fail"`); default `None` is
  a no-op so existing CLI behaviour and all tests are unaffected.
- New headless test `test_link_status_observer` in `test_com.py` covers the
  state-machine, byte-rate, NAK→ACK and timeout→fail paths without hardware.

## 2026-07-01 — Protocol versioning + file timestamps + Windows mount + wiki/process bootstrap

**Protocol versioning (T_VERSION=16):** Host sends T_VERSION once at session start;
a v1 agent replies ACK+[0x01]; a v0 agent returns empty ACK.  All v1 extensions
are gated on the negotiated version, keeping old agents fully compatible.

**File date/time preservation (v1):**
- `xfercom.asm`: added `do_getftime`/`do_setftime` helpers (INT 21h AH=57h);
  `serve_list` now includes packed FAT time+date in ENTRY packets (between size
  and name); `serve_get` reads file date/time before closing and appends it to
  the CLOSE payload; `.h_close` reads date/time from the host's v1 CLOSE and
  calls `do_setftime` on the open handle.  XFER.COM grows from ~2489 to 2636 bytes.
- `host.py`: added `T_VERSION`, `epoch_to_fat`, `fat_to_epoch`,
  `Link.query_version()`, `Link.proto_version`; updated `upload_file_once`
  (appends FAT date/time to CLOSE payload when v1), `download_file_once` (parses
  date/time from CLOSE and applies via `os.utime`), `list_dir` (returns 4-tuple
  with mtime), `_dir_one`, `_walk_remote`, `_Job` (mtime field).
- `mountfs.py`: `Node` gains `mtime` slot; `_ensure_listed` stores mtime from
  directory listings; `_attr` uses `node.mtime` so `ls -l` shows real DOS dates.

**Windows mount support (WinFsp):**
- `mountfs.py` now tries `fuse` (fusepy/libfuse) first, then falls back to
  `winfsp.fuse` (WinFsp's fusepy-compatible binding) when not on Linux.
  `os.getuid()`/`os.getgid()` guarded with `hasattr` for Windows compat.
  `st_uid`, `st_gid`, `st_nlink`, `st_mode` remain but are cosmetic under WinFsp.
- README.md: added Windows/WinFsp section.  Needs testing on a real Windows machine.

**Test suite fixes and additions:**
- Fixed two pre-existing regressions introduced by the CLI arg-parsing commit:
  `test_framing` now pre-seeds `v_base=0x3F8` (since `send_packet`/`read_frame`
  are called without running `parse_args`); `_boot()` now writes a proper PSP
  command tail (0x0D at 0x81) so `parse_args` sees no args and uses defaults.
- `_boot()` calls `link.query_version()` so all tests run with the correct
  `proto_version` set.
- Added `test_version_and_timestamps()`: verifies version=1, ENTRY date/time
  parsing, download mtime via `os.utime`, and upload `do_setftime`.
- Updated `test_size` limit from 2200 → 2800 (CLI args + timestamp additions).

**Docs + process bootstrap:**
- Updated `PROTOCOL.md`: added versioning section, T_VERSION packet, v1 ENTRY/CLOSE
  layouts, FAT date/time format note.
- Seeded `docs/wiki/` with index, log, and initial wiki pages.
- Updated root `CLAUDE.md` with project overview, key files, and standing
  per-session workflow (improvements checklist, changelog, wiki).
- Updated `docs/improvements.md`: ticked off timestamps and Windows mount;
  added new follow-up items.

## 2026-07-01 — Ingest docs/raw/1/ into the wiki: 16-bit real-mode reference (DOS + bare-metal)

Ingested the reference corpus in `docs/raw/1/` (OSDev/Wikipedia articles, the
clean 8086 instruction-set HTML reference, the full NASM manual, the Sybex
"Programming the 8086/8088" book, and Ralf Brown's Interrupt List) into
`docs/wiki/`, so the project has on-hand documentation for both DOS-based and
bare-metal 16-bit real-mode assembly programming.

- New concept/reference pages: `x86-16bit-cpu.md`, `8086-instruction-set.md`,
  `bare-metal-boot.md`, `bios-services.md`, `dos-int21-api.md`,
  `debugging-dos-programs.md`. Each is cross-referenced against `xfercom.asm`'s
  actual usage (e.g. `8086-instruction-set.md` documents the exact
  80186+-only instructions `cpu 8086` forbids; `bios-services.md` notes that
  `xfercom.asm` bypasses INT 14h in favor of direct 8250 UART port I/O).
- New source-summary index pages under `docs/wiki/sources/` for the three
  references too large to inline: `nasm-manual.md`, `ralf-brown-interrupt-list.md`,
  `programming-8086-8088.md` (flags the source book's OCR quality issue).
- Fixed the pre-existing orphaned `x86-real-mode.md`: corrected stale
  `sources:` paths, repaired dangling `[[sources/nasmdoc]]` /
  `[[sources/bios-and-boot]]` / `[[sources/msdos-int21]]` links, removed
  references to a different project's pyc/OpenWatcom toolchain, and added it
  to `docs/wiki/index.md` (it was never indexed).
- Flagged (not fixed) two pre-existing dangling references in the older
  `msdos-*.md` pages from a prior project incarnation — see `docs/improvements.md`.

## 2026-07-11 14:20 — host.py CLI now performs the T_VERSION handshake

`_cli` never called `link.query_version()` (only mountfs.py/mountgui.py did),
so every CLI command parsed T_ENTRY packets with the v0 layout regardless of
the agent's version. Against a v1 agent whose FAT timestamps are zero (e.g.
the HarvaC port), `dir` names were parsed from the zeroed time/date words and
came back blank. One line added after `Link(transport)`: the handshake maps
old agents' empty ACK to v0, so behaviour with legacy agents is unchanged.

## 2026-09-19 12:06 — Show mtime in `dir` output; CLI queries agent version at session start

- `host.py` `print_dir`: directory listings now show the modification
  date/time of each entry (files and directories) when the agent provides it
  (v1); column widths widened to fit.
- `_cli`: calls `link.query_version()` after opening the link, so the CLI
  negotiates the protocol version at session start (previously only the test
  harness did this via `_boot`).
- `.gitignore`: ignore local test artifacts (`floppy.img`, `tmp/`).

## 2026-11-29 — XC.COM, the C agent (protocol v2)

Added `xc.c`, `xc.h`, `xc_proto.c`, `xc_uart.c`, `xc_fs.c`, `xc_video.c`,
`xc_exec.c`, `xc_sector.c`, `xc_tsr.c` and `make xc`: an Open Watcom tiny-model
8086 `.COM` (~18 KB) speaking the same framing and types 1–16 as `XFER.COM` and
reporting protocol version 2. `XFER.COM` is byte-identical and unchanged.

Features on top of `XFER.COM`: `T_INFO` (17), `T_EXEC` (20, run a command and
stream its output), `T_SCREEN` (21, text page / memory dump / geometry),
`T_EOF` (22), `T_TSR` (23) and `T_SECTOR` (24, INT 25h imaging).

Host side: `host.py` gained `info`, `exec`, `screen`, `image`, `tsr` plus
`Link.read_stream/exec/screen/sector/tsr`, gated on protocol v2; `screen.py`
renders captures to text/ANSI/PNG. Nothing existing changed behaviour.

Tests: `tests/xc_e2e.py` (31 checks in DOSBox-X `cputype=8086_prefetch`),
`tests/xc_tsr.py` (11 checks), `tests/xc_harness.py` (emulator harness),
`make e2e` / `make test-xc`. `test_com.py` still passes unchanged.

Also added `run_dosbox_x.sh`, `tools/make_toolkit_disk.py` (bootable toolkit
floppy with both agents) and `docs/HARDWARE-8086.md`.

Resident mode: implemented and measured, then **disabled** — the Watcom
tiny-model `_interrupt` prologue loads DS with segment 0 for a `.COM`, so a
timer hook written in C wedges the machine. `XC /R` now refuses with a pointer to
`docs/wiki/xc-tsr.md`.

## 2026-11-29 21:45 — Protocol v3: reboot on request, and no more wedging

Protocol version 3 adds `T_REBOOT` (25): the host can reset the machine (warm or
cold) after the agent has ACKed and flushed the transmitter, so a target stuck in
something else can be brought back to its `AUTOEXEC.BAT`. Host side:
`host.py reboot [--cold] [--no-wait]` plus `Link.reboot()` / `Link.wait_for_agent()`.

Same release fixes two real failures found on the Pocket8086:

- `read_frame_to()` gives every receive a ~220 ms deadline, so
  `send_packet_wait_far()` exhausts `MAX_RETRY` and returns to idle instead of
  blocking forever. Abandoning a stream from the host (closing the port, Ctrl-C)
  used to wedge the agent in ACK-wait; verified on hardware that it now recovers
  by itself in ~2 s.
- The banner goes to the DOS screen (INT 29h) rather than out COM1, where the
  operator could not see it and the host silently discarded it.

Also: `pyproject.toml` gained the `screen = ["pillow"]` extra that README.md had
been telling people to install since the first commit, and the test suites now
assert "protocol v2 or newer" instead of hard-coding version 2.

## 2026-11-30 00:40 — A restartable Windows bench for WINX.EXE (QEMU)

`WINX.EXE` had only ever been run on the Pocket8086, where a wedged agent means
a human walking over to power-cycle a real 8086. `tools/winx_bench.py` gives the
same Windows runtime in QEMU/KVM — WfWg 3.11, COM1 on a Unix socket, monitor for
screendump/`sendkey`, `down` as a reset button — plus an `inject` that copies
`WINX.EXE` and an `AUTOEXEC.BAT` onto the image through `qemu-nbd`.

Getting it to answer took four separate bugs, all documented in
`docs/wiki/winx-bench.md`:

- a socket given a timeout *before* `connect()` is non-blocking, so the connect
  fails; QEMU's serial listener has a backlog of 1, and the failed attempt can
  occupy it — the next client then connects and gets silence, which reads as
  "agent dead, version 0";
- `wait_for_agent()` returned a `Link` whose socket it had already closed, so
  `info()` right after a successful version 3 reported 0;
- `AUTOEXEC.BAT` written with LF instead of CRLF is executed by DOS as one line,
  so `WIN` never started;
- WfWg opens a modal "network was not started" dialog that keeps the foreground,
  so `WINX.EXE` does not run until `sendkey ret`.

With the bench working, the check found a real defect: `T_SCREEN` mode 0
crashes `WINX.EXE` on a 1280x800 **24 bpp** guest display (an application-error
dialog appears and the agent stops answering), so the capture path needs a
depth/size cap, not just a memory budget.

## 2026-11-30 02:05 — WINX.EXE: a capture that actually works, and six bugs the bench found

The QEMU bench (`tools/winx_bench.py check`, 12 assertions, all green) turned the
Windows agent from "answers T_VERSION" into something whose screen capture is
verified pixel-for-pixel. Six defects came out of it:

- **`T_SCREEN` mode 9 killed the agent.** `0xB8000000` is a real-mode far
  pointer; in protected mode the selector is invalid, so it is a GP fault that
  Windows shows as "An error has occurred in your application". It is now
  refused when `GetWinFlags() & WF_PMODE`.
- **A seam in the protocol.** `T_ACK` (0x10) equals `T_VERSION` (16) and `T_NAK`
  (0x11) equals `T_INFO` (17), so the host's ACK of a DATA packet looked like a
  version request and the agent answered it — shifting every later sequence
  number. Now disambiguated by direction: mid-stream, an empty 0x10/0x11 packet
  is the host's reply.
- **Silent truncation at 632 bytes.** `send_stream()` queued all packets at once
  and `tx_byte()` drops on overflow, so the 4000-byte text page lost its tail.
  Replaced by a paced state machine (one packet per host ACK, 3 s abandon).
- **Keepalives.** A GDI capture takes seconds per band and host.py allows ~8 s
  per frame, so the host declared the link dead. A zero-length DATA packet per
  band restarts the deadline and costs no payload.
- **How not to ask GDI for pixels.** 8 bpp with a supplied table → right shapes,
  nonsense colours; 16 bpp → `GetDIBits` fails; "native 8 bpp" of a 24 bpp
  screen → per-pixel noise, a 2 MB file. What works: capture at the device's own
  depth, and above 8 bpp quantise 24-bit BGR to a 3-3-2 index with our own
  palette. 150,080 → 23,395 B (43.8:1), and the rendered PNG matches the QEMU
  screen.
- **`biHeight` must describe the whole bitmap** even when one band is requested,
  or `GetDIBits` fails.

`SHOT.RLE` is now `WXR2` with the palette in the file; `winx_screen.py` decodes
4/8/16 bpp and still reads the old `WXR1`. XFER.COM is byte-identical
(`9488ec34…`), `test_com.py` says ALL TESTS PASS, `tests/xc_e2e.py` is 31/31.

## 2026-11-30 09:15 — WINX.EXE shows what it is doing, and a Wine display bench

The agent window used to be an empty white rectangle. It now shows the build
stamp (date + short SHA, from a Makefile-generated `winx_build.h`), port, baud
and protocol, whether a host is connected, what it is doing right now with a
progress bar, packet/byte/CRC counters, peak throughput, uptime, the DOS clock
and the Windows version. `T_INFO` returns the same seven lines, so a host can
read the status without a monitor — and the agent rewrites `WINX.DAT` every
second with the identical text, which is both a no-monitor readout and the
oracle that made the rendering bugs findable.

`tools/winx_wine.sh` runs the agent under Wine on a private Xvfb display (about
10 seconds for a cycle, against ~90 for a QEMU boot). It is a *display* bench
only: the agent uses raw `in`/`out` UART accesses, which under Wine hit the
host's real I/O ports, so the protocol does not work there (`version: 0`).

Three rendering bugs, all found by comparing `WINX.DAT` with the screenshot:

- `SelectObject(hdc, GetStockObject(SYSTEM_FIXED_FONT))` leaves the DC with an
  unusable font in this WfWg 3.11 *and* under Wine: `GetTextMetrics` returns
  `h = -23` and every string, literals included, is drawn as unrelated glyphs.
  Proved with a three-line test program; the window keeps the DC's own font.
- `WM_ERASEBKGND` was suppressed on the assumption that the paint code covers
  every pixel. It does not, so a line that got shorter left the old text behind.
- `strlen()` on a far pointer in a large-model build returned too large a
  length; `status_line()` now returns its own.

Verified on the real WfWg 3.11 (QEMU): the window renders cleanly, `check` is
12/12, and `T_INFO` reports `Win 3.10 protected mode`.

## 2026-11-30 11:48 — WINX built twice: WINX.EXE (in/out) and WINX32.EXE (CreateFile)

The agent's only platform-dependent part was its serial port, so it is now the
seam `xcserial.h` and there are two implementations, each linked into its own
executable:

- `WINX.EXE` — `xcserial_native.c`, `in`/`out` on the 16550. Windows 3.x on real
  hardware. Unchanged behaviour: `winx_bench.py check` still 12/12 on WfWg 3.11
  (QEMU), status line now reads `Port COM1 0x03F8 in/out at 57600`.
- `WINX32.EXE` — `xcserial_win32.c`, `CreateFile("COM1")` + `COMMTIMEOUTS`.
  Runs under Wine. `winx32_wine.py check` 11/11.

`xcserial_win32.c` answers the same `inport()`/`outport()` calls the UART code
makes and presents a 16550-shaped register view over the handle, so `winx.c`
keeps one copy of the framing, packets, streams and window with no `#ifdef`
around its UART code. Four `#ifdef WINX_WIN32` spots remain, each for a genuine
16/32-bit API difference: `WF_PMODE` (Win16-only), the WndProc declaration,
`SetTimer`'s return type, and the date/time source.

Measured, before writing the second backend — why the Win16 COMM API could not
do this job under Wine: `OpenComm("COM1")` returns a valid id and `WriteComm`
reaches the host, but `ReadComm(id, buf, 32)` blocks until all 32 bytes arrive
and `GetCommError` blocks whenever the queue is empty. A cooperative agent may
never wait on the line, and Win16 has no non-blocking read. The DOS route fails
the same way (INT 21h AX=4406h answers "ready" on an empty queue, then AH=3Fh
blocks). `CreateFile` gives a read that returns 0 bytes immediately, and Wine
maps the name through `dosdevices`/`HKLM\Software\Wine\Ports`.

Two bugs in the new code, both found by running it: the 24 bpp capture path
assumed a 24 bpp device, and a Wine (X11) screen is 32 bpp, so `GetDIBits` failed
and the capture came back as a bare header — the rule is now "capture at
whatever depth the device really is"; and the bench's pty transport returned the
ACK plus the first bytes of the next frame, which `host._read_frame()` read as
garbage, so it now keeps a read buffer.

Also: `winx32_wine.py` / `.sh` — a Wine bench with the same checks as the QEMU
one, starting in ~1 s instead of a full Windows boot. It sets the port mapping
in the registry, because Wine rewrote the `dosdevices/com1` symlink back to
`/dev/ttyS0` twice, and it kills a stale `WINX32.EXE` first, because `wineserver
-k` left one running that answered every request while the new instance could
not open the port.

Verified: `make WINX.EXE` and `make winx32` both warning-free; `winx_bench.py
check` 12/12 (QEMU, WfWg 3.11); `winx32_wine.py check` 11/11 (Wine 11.22); capture
decodes to a correct 1024x768 PNG; `test_com.py` ALL TESTS PASS (XFER.COM
sha256 unchanged); `xc_e2e.py` 31 passed, 0 failed.

## 2026-11-30 15:38 — WINX gets the file API: upload, download, dir, edit, mount

The Win16 agent answered four packet types (`T_VERSION`, `T_INFO`, `T_SCREEN`,
`T_QUIT`) and NAKed everything else, so a Windows 3.x machine could be *seen*
over the serial line but not *used*.  It now speaks the whole frozen protocol
except the three types that make no sense for a Windows application (TSR, raw
sectors, reboot), and `host.py`/`mountfs.py` drive it unchanged.

| | before | after |
|---|---|---|
| upload / download | NAK | `T_OPEN`/`T_DATA`/`T_CLOSE`, `T_GET` |
| listing | NAK | `T_LIST`/`T_ENTRY` |
| edit in place | NAK | `T_PREAD`/`T_PWRITE` |
| create/rename/delete | NAK | `T_MKDIR`/`T_RMD`/`T_REN`/`T_DEL` |
| run a command | NAK | `T_EXEC` |
| mount | impossible | `tools/winx_mount.py` |
| CAPS line | — | `caps 1-17,20-22` in the status window and `T_INFO` |

### The seam

The disk became a second platform seam next to the serial port: `xcfiles.h`
declares a neutral file API, `xcfiles_win16.c` implements it with `_dos_open`/
`_dos_findfirst`/`_dos_getftime`, `xcfiles_win32.c` with `CreateFileA`/
`FindFirstFileA`/`FileTimeToDosDateTime`.  `winx.c` therefore has **no** `#ifdef`
around any file code -- it does not know which backend is linked, exactly as it
does not know which serial backend is linked.

Binary mode matters and cost a measurement: the Win16 opens pass the Watcom
`honour=1` flag (0x8000) or DOS text mode strips every CR from a downloaded
text file (the bug documented in `xc_exec.c`).

### Three bugs that only a real transfer could find

1. **Deafness (the Phase-1 blocker).** `keepalive()` kept a *count* of
   outstanding pings and `wire_ack()` consumed any empty `0x10`.  `T_ACK` is
   0x10 and so is `T_VERSION`, so after a capture the agent swallowed every
   version query: measured on the Pocket8086, 200 in a row ignored, answering
   only after ~111 empty ACKs were pushed at it.  Keepalives now carry a
   sequence number chosen by the agent and only an ACK echoing one of those is
   consumed.
2. **Upload corruption, 12,036 B becoming 24,072 B.**  The host ACKs the
   *terminal* `T_CLOSE` of a listing or download too, and that ACK arrived when
   nothing was "active" -- so it was dispatched as a `T_VERSION` request and the
   reply landed in front of the next `T_OPEN` ACK.  The host retried, the agent
   re-opened and truncated under a second record, and the upload doubled.
   `dl_wait`/`ls_wait` now record "a frame is out and its ACK is still owed".
3. **A capture that was still capturing.**  The capture loop never read the
   UART, so keepalive ACKs queued until it returned; anything whose ring entry
   had gone was then dispatched as a real request.  The loop now drains the
   transmitter and polls the receiver per band, and only pings when the wire has
   been quiet for >1 s (a fast capture sends none at all).

### T_EXEC is `WinExec`, not `system()`

`system()` returns -1 in Win16 with a valid `COMSPEC` in the environment --
measured with a six-line probe program on the QEMU bench (`system_rc=-1`,
`sys1_open=-1`: the redirect never ran).  Win16 has no spawn and Watcom's
`system()` is a stub.  So `T_EXEC` writes a two-line batch file, launches
`<COMSPEC> /C WINX$$.BAT` with `WinExec()`, and polls for the `WINX$$.RC` file
the batch's `ECHO %ERRORLEVEL%>` writes -- that file *is* "the child finished" --
while pumping the message loop and the serial line.  A command that never
returns is bounded at 60 s.  `%ERRORLEVEL%` has to be on its own line: COMMAND.COM
expands it when it reads the *next* line, so `cmd & echo %ERRORLEVEL%` on one
line would report the previous command's code.

### Paths

The host sends relative paths (`README.TXT`), and they must land next to the
agent, not in `C:\WINDOWS`.  The first attempt prefixed the module directory
onto every relative path; that truncated to nothing under Wine (`Z:\home\...`,
where the module path exceeds any 80-byte buffer) and every open failed.  The
agent now `chdir()`s to its own directory once at start-up and passes relative
paths through untouched -- no buffer, no truncation, and `T_EXEC`'s commands run
there too.

### Host-side fixes found along the way

- `host.py exec --timeout` was parsed and then ignored (a dead `pass` stub); a
  command slower than the link's 3 s default failed.  It now sets the deadline.
- `tools/winx32_wine.py`'s pty transport returned empty after a *single* 100 ms
  poll instead of waiting out its timeout, so every slow reply looked like a
  dead link.  It now loops until the deadline, like `host.SerialTransport`.

### Verified

- `tools/winx_bench.py check` — **24 checks** on WfWg 3.11 in QEMU, including
  upload/download round-trip against the guest's own disk, ranged I/O, all four
  name operations, `T_MSG`/`T_RAW`, and `exec` (`VER` → `MS-DOS Version 6.22`).
- `tools/winx32_wine.py check` — **24 checks** on Wine 11.22.
- A real FUSE mount (`fusermount`, `cp` in/out, `cat`, `mv`, `rm`, `mkdir`,
  `rmdir`) against the Wine bench: all pass.
- Three captures and three execs in a row leave `query_version()` at 3.
- `test_com.py` ALL TESTS PASS, `XFER.COM` sha256 unchanged
  (`9488ec34…`), `xc_e2e.py` 31 passed / 0 failed.
- New `WINX.EXE` (21,956 B) uploaded to the Pocket8086 via XC.COM and read back:
  sha256 `8c0c5358…` identical on both ends.

### 57600 is too fast for this agent on a real 8086

Uploading the new `WINX.EXE` to the Pocket8086 (Windows 3.00 real mode) ran at
**42 B/s instead of 2.5 KB/s**, with the agent reporting `bad CRC 82`.  The cause
is arithmetic, not a bug in the framing: at 57600 a byte arrives every 174 us, so
the 16550's 16-byte FIFO holds **2.8 ms** of slack, and this agent only polls
when Windows schedules it.  One disk write or one window paint on an 8086 takes
longer than 2.8 ms, the FIFO overruns, and the host retries the frame.  `XC.COM`
does not suffer this because a DOS program polls in a tight loop.

Three changes, in order of effect:

1. **The line speed is now a command-line argument**: `WIN WINX.EXE 9600`.  At
   9600 a byte takes 1.04 ms and the FIFO holds ~16 ms, which is more than any
   Windows interruption here.  No argument keeps 57600, so existing shortcuts are
   unchanged.
2. The once-a-second `WINX.DAT` write and the repaint are **skipped while a
   transfer is running** (a disk write or a GDI text draw is exactly the
   interruption that overruns the FIFO).
3. `rx_poll()` drains up to **512** bytes per call instead of 128.

Also fixed on the way: the capture sent one keepalive per band, and a 640x480
capture on the 8086 produced more keepalives than the 16-entry sequence ring
could name — the excess ACKs matched nothing and were dispatched as `T_VERSION`
requests, so `screen` failed with "timeout/garbage" while the agent stayed
healthy.  `keepalive()` now refuses to queue more pings than the ring can name
(which also self-limits if the host stops ACKing), the ring is 32 entries, and a
ping updates `st_ms` so the "only if the wire has been quiet for >1 s" test
actually fires.

## 2026-11-30 17:37 — WINX.EXE fits again: DGROUP cut from 69,707 to 44,427 bytes

The new `WINX.EXE` (a7dc395) would not start on the Pocket8086 — Windows 3.0
showed *"Insufficient memory to run this application; close one or more Windows
applications and try again"*, both from a `WIN WINX.EXE` prompt and directly
from Program Manager, before any of our code ran.  The old 50f66e4 build started
fine on the same machine.

The number that decides this is in the map file, not in the dialog: a Win16
program's near data is one segment (DGROUP) that the loader must allocate
*whole*, plus the stack, or it refuses to start the application at all.

| Build | Minimum memory (linker) | Starts on the Pocket |
|---|---|---|
| `50f66e4` | 50,021 B | yes |
| `a7dc395` | 69,707 B | **no** |
| this build | **44,427 B** | expected yes |

The growth was this session's file API, and 17,428 bytes of it were a single
static: `bandbuf`, the screen-capture band buffer, sized
`SHOT_HDR + SHOT_SRC_MAX * SHOT_BAND_ROWS + 1024` = 20 + 4096x4 + 1024 for the
widest 24 bpp row any bench produces.  On the Pocket (640x480, **4 bpp**) a band
needs a few hundred bytes.  `execbuf` (8 KB, T_EXEC capture) was the second
offender.

Both now come from the **global heap** — far memory, outside DGROUP — and the
capture band buffer is allocated only while a capture runs.  `GetDIBits()`
already wants a far pointer, so no other code changed shape.  The small row
buffers (`rowbuf`/`pbbuf`/`palbuf`, 4,928 B) stay near on purpose:
`pb_pack()` takes near pointers, and casting a far pointer into a near parameter
compiles silently in Watcom and then reads the wrong segment.

`T_EXEC` stages through the existing near `fbuf` chunk buffer, because `fx_read()`
is a near-pointer call in a small-model build.

Verified: `tools/winx32_wine.py check` 24/24, `tools/winx_bench.py check` 24/24
(WfWg 3.11, 24 bpp, capture 37,072 B decoded), `test_com.py` ALL TESTS PASS,
`tests/xc_e2e.py` 31 passed / 0 failed.  `XFER.COM` and `XC.COM` sha256
unchanged.  The real 8086 start is still to be confirmed by the operator.

## 2026-11-30 19:30 — Setting the clock exposed four T_EXEC and upload bugs

Asked to set the date and time on the Pocket8086. `DATE`/`TIME` are interactive
and cannot be driven through `T_EXEC`, which turned out to be four separate
faults plus one missing feature.

### 1. An interactive command hung the agent and left COMMAND.COMs behind

`exec DATE` printed "Enter new date (mm-dd-yy):" and waited for a keystroke that
can never arrive: `WinExec` gives the child an inherited console, and Windows
owns the keyboard.  The command outlived the agent's 60 s timeout, and every run
left one more `COMMAND.COM`.  <NUL on stdin did **not** terminate it.

Fixed by prefixing the command with `ECHO.|`, the DOS idiom for "one empty line
then end of input".  Measured on the WfWg 3.11 bench: **81 s → 1.2 s**.

### 2. Concurrent commands returned each other's output

The scratch files were the fixed constants `WINX$$.BAT/.TMP/.RC`.  A timed-out
child finishes late and writes its own `.RC`, so the *next* `T_EXEC` saw a stale
RC, concluded "done", and read whichever `.TMP` was on disk.  Measured:
`exec VER` returned `DATE`'s text, `exec ECHO HI` timed out, and the agent then
answered protocol v0 to everything with orphans left running.

Scratch names are now per-command (`WXn0.BAT`, `WXn0.TMP`, `WXn0.RC`).

### 3. An interrupted upload wedged the agent for good

The upload record table has 4 entries and a slot was only freed by `T_CLOSE`.
Abandoned uploads (host killed, Ctrl-C) left records latched **with their file
handles open**, so every later `T_OPEN` was NAKed — while `T_INFO` still
answered, which made the agent look healthy.  On the Pocket this took two
interrupted uploads to make a 23 KB upload impossible: 4000 retries of
"no ACK for packet type 1".  `T_OPEN` now reclaims records that have seen no
DATA for 15 s.  Verified: five killed uploads in a row, `T_OPEN` still works.

Side effect worth knowing: an interrupted upload **truncates the target file**,
because `T_OPEN` creates/truncates before the first byte arrives.  On the Pocket
this left `WINX.EXE` as a 512-byte stub.

### 4. T_EXEC's timeout is 20 s, not 60

It is also the worst case the host waits, and `host.py`'s stream deadline is ~8 s.

### New: T_SETTIME (type 26) and `host.py setclock`

Win16 has no `SetCurrentTime` — `win16.h` declares only the getter
`GetCurrentTime`.  DOS has both, and the agent already reaches DOS for every file
call, so `fx_setclock()` uses `INT 21h` AH=2Bh (set date) and AH=2Dh (set time),
implemented in both file backends.

```
host.py setclock                 # now, local time
host.py setclock "2026-11-30 19:30"
```

Payload `year(2 LE) month day hour minute second`, reply 1 status byte: bit 0 =
date refused, bit 1 = time refused.  DOS validates, so `02-30` is refused and
nothing is stored.  Verified on the bench: status 0 sets `2030-12-31 23:59`,
status 1 refuses `2030-02-30` and leaves the clock alone.

### New: `tools/setclk.asm` → `SETCLK.COM` (347 bytes)

```
SETCLK 20261130193000
```

Sets date and time in one non-interactive call and returns an exit code.  It
exists because `T_EXEC` is unreliable on Windows 3.00 real mode, and because it
tests the same `INT 21h` path `T_SETTIME` uses.  Verified on the bench.

Gotcha found while writing it: DOS supplies the command tail as
`" <args> "` — a **leading and a trailing space**.  The first version parsed 16
characters instead of 14 and read the trailing space as a digit, so every
invocation printed its usage message.

Verified: `winx_bench.py check` 24/24, `winx32_wine.py check` 24/24,
`test_com.py` PASS, `xc_e2e.py` 31/0.

## 2026-11-30 20:49 — Pacing, and an upload that survives a lost frame

The clock was set and verified on the Pocket8086 (see the entry above), but a
plain `host.py upload` of the same 23 KB agent kept wedging.  Two causes, both
addressed.

### The host was outrunning the target

`Received 93089 B, Packets in 805, bad CRC 70` — one frame in eleven was being
corrupted, with retries compounding it.  A polling agent on an 8086 only gets the
CPU when Windows schedules it, and a byte that arrives during a DOS call is gone.

`Link(pace=...)` now inserts a delay between packets.  `host.py` picks **20 ms**
automatically for a real port at 19200 baud or slower; sockets and ptys get 0, so
the emulator benches and the Wine bench are untouched.

### One lost frame restarted the whole file

`T_OPEN`/`T_DATA` is positional — DATA packets have no offset — so a single lost
frame means the host must resend the file from the beginning.  On a link that
loses a frame now and then, a large file therefore **never finishes**; it is not
slow, it is impossible.  That is what the retry storms in the log were.

`upload --chunked` uses `T_PWRITE`, which carries an explicit offset:

```bash
host.py --port /dev/ttyS0 --baud 9600 upload --chunked WINX.EXE
```

A failure costs one 128-byte chunk, and it needs no upload record, so it cannot
latch one of the agent's four slots.  It is slower on a clean link (one round
trip per chunk) and that is the point of making it a flag rather than the
default.

Also: `upload_file_once()` now releases its upload record when a DATA packet
fails, instead of leaving a latched slot behind for the next attempt to trip
over.

### Verified on the real machine

```
$ host.py --port /dev/ttyS0 --baud 9600 upload --chunked WINX.EXE
WINX.EXE -> WXFRESH.EXE: 23822 B (chunked, verified by read-back)
   read back 23822 B: IDENTICAL
```

47 B/s on that link — slow, but it *completed*, several times, which the
positional path could not.  `test_com.py` PASS, `winx32_wine.py check` 24/24.

### Still open

`T_OPEN` itself remains slow enough on this machine to lose frames even with
20 ms of pacing, so the ordinary upload path is not reliable there yet.  See
`improvements.md`.

## 2026-11-30 23:48 — Both ideas implemented: T_REEXEC (self-replacement) and the trampoline

### T_REEXEC (27) — the agent replaces itself

The running EXE cannot be overwritten from outside, and once the agent quits
nothing restarts it, so every WINX change used to cost a human at the machine.

Three designs were tried. Each rejected one was rejected by **measurement**, not
by reasoning, and the measurements are worth keeping:

1. *Quit, and let a batch rename and relaunch.*  Two assumptions, both tested:
   - "a `WinExec`'d batch does not outlive its parent" — **false**.  A heartbeat
     batch kept appending to `BEAT.LOG` after `T_QUIT`; 14,394 lines survived
     (read back from the guest image).
   - "the batch can relaunch a Win16 app" — **false, and fatal**.  From a DOS box
     inside Windows, `WINXTEST.EXE` prints `This is a Windows 16-bit executable`
     (the NE DOS stub) and `WIN WINXTEST.EXE` prints `You are already running
     Enhanced mode Windows.`  Neither can start a Win16 app, so this design can
     never work.
2. *Same, but the agent also writes the batch differently.*  Two real bugs found
   on the way — the rename line was missing its `REN` keyword (so `WINX.EXE` was
   deleted and never replaced, leaving the machine with no agent at all), and
   `SET /A` was used to bound the retry loop, which DOS 6.22's `COMMAND.COM` does
   not have.  Both moot now.
3. **Shipped: the agent `WinExec`s the new file, waits 1.5 s while still
   servicing the UART, then quits.**  A Windows API is the only thing that can
   start a Win16 application, which means it must happen before we go.

It deliberately does **not** rename: neither file can be renamed while it is the
running image, and the window between quitting and renaming has nobody to do it.
So the old EXE stays on disk and the new one is what runs — check the build stamp,
not the filename. And it does **not** quit if `WinExec` fails, because an agent
that quits without a successor needs a human.

Verified on the WfWg 3.11 bench: 24,904 B uploaded as `WNXNEW.EXE`, `T_REEXEC`,
and 8 s later the screen shows a **fresh** window (`Up 0:00:14`, `Packets in 0`).

### The trampoline (28/29) — works on real mode only, and that is the honest result

`T_LOAD` uploads up to 512 bytes of machine code; `T_CALL` far-calls offset 0.
Built to attack the real weakness: a Win16 agent only reads the UART when Windows
schedules it.

On protected mode it **cannot work**, and finding out why took two faults that
each moved one instruction:

| Attempt | Result |
|---|---|
| far-call the heap block's data selector | `#GP ... at 0001:15B3` — the `mov es,si` that loads it |
| far-call an `AllocDStoCSAlias()` code alias | `#GP ... at 0001:15B7` — the far `call` itself |

Windows will not transfer control into memory it did not load as an executable
segment, and Win16 has no API that changes that. So on protected mode (and on
Win32) `T_LOAD` answers **status 2**, "this Windows cannot run uploaded code",
instead of faulting — a fault kills the agent and needs a human. `T_INFO`'s caps
line advertises `,28-29` only where the feature is usable.

On real mode (Windows 3.0 on the 8086 — the machine this is for) segments carry
no protection and the same call is simply correct. That path is **not yet
measured**; `rxone.asm` (59 B, polls one COBS frame) is the first experiment.

Two convention bugs worth recording, both silent:

- The first `parm` list put `max_frames` first, so it landed in `AX` — the entry
  *offset* — and the block was entered at offset 1, past its `push bp`.
- The block was given `ES:BX = agent DGROUP:counter` to write its result into,
  which assumed ES was a data selector; that stopped being true the moment the
  entry selector became a code alias. It returns in `AX` now.

### A third bug, found while testing: a receive re-entrancy fault

A "pump the UART between DATA packets" optimisation was added and had to be
removed. `pk` is the decoded-packet buffer and the T_DATA handler is still
reading `d`/`dlen` out of it; pumping calls `dispatch_frame()` →
`cobs_decode(..., pk)`, so the handler continues with a *different* packet.
Measured on the bench: the next frame was processed with the wrong crc/length,
the upload never acknowledged, and `host.py` retried `T_OPEN` until it timed out.
The receive path is not re-entrant and making it so needs a packet queue.

Also fixed: `host.py reexec` waited for the new agent on transports it never
closed, so on a Unix-socket bench (backlog of one) the *second* attempt could not
connect — a working hand-over looked dead.

Verified: `winx_bench.py check` 24/24, `winx32_wine.py check` 24/24, `test_com.py`
PASS, `xc_e2e.py` 31/0, trampoline refusal 3/3, hand-over PASS.
