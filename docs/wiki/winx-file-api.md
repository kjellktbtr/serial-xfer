---
title: WINX's file API — the disk seam and the paced state machines
type: code-map
sources:
  - xcfiles.h
  - xcfiles_win16.c
  - xcfiles_win32.c
  - winx.c
  - host.py
  - mountfs.py
  - tools/winx_mount.py
related:
  - "[[winx-two-builds]]"
  - "[[winx-bench]]"
  - "[[mount-fs]]"
  - "[[wire-protocol]]"
created: 2026-11-30
updated: 2026-11-30
confidence: high
---

# WINX's file API

Until this work `WINX.EXE` answered four packet types — `T_VERSION`, `T_INFO`,
`T_SCREEN`, `T_QUIT` — and NAKed everything else. It could be *seen* over the
serial line but not *used*. It now speaks the whole frozen protocol except
`T_TSR` (23), `T_SECTOR` (24) and `T_REBOOT` (25), which are deliberately absent
for a Windows application, so `host.py` and `mountfs.py` drive it unchanged.

## The disk seam

The UART was already a seam (`xcserial.h`). The disk is the second one, for the
same reason: Win16 reaches DOS with `_dos_open`/`_dos_findfirst` and Win32 has no
such calls at all.

| File | Implements | Links into |
|---|---|---|
| `xcfiles.h` | the neutral surface (`fx_*`), `fxent_t` | both |
| `xcfiles_win16.c` | `_dos_open/_dos_read/_dos_write/_dos_findfirst/_dos_getftime`, `mkdir/rmdir/remove/rename`, `chdir` | `WINX.EXE` |
| `xcfiles_win32.c` | `CreateFileA/ReadFile/WriteFile/SetFilePointer/SetEndOfFile`, `FindFirstFileA`, `FileTimeToDosDateTime`, `SetCurrentDirectoryA` | `WINX32.EXE` |

`winx.c` contains **no file `#ifdef`** — it does not know which backend is
linked, exactly as it does not know which serial backend is linked.

Two details that are easy to get wrong:

- **Binary mode.** The Win16 opens pass `0x8000` (Watcom's `honour=1` flag). In
  text mode DOS strips every CR from a downloaded text file — the bug already
  documented in `xc_exec.c`.
- **Truncation.** DOS shortens a file with a zero-length write at the file
  pointer; Win32 has `SetEndOfFile`. `fx_truncate()` therefore does the DOS idiom
  on one side and the explicit call on the other, and `host.py`'s `truncate`/
  `create_empty` (a zero-length `T_PWRITE`) work on both.

## Three paced state machines

A cooperative agent may not block, so anything that sends more than one packet is
a state machine stepped one packet per incoming ACK:

| What | State | Started by | Stepped from |
|---|---|---|---|
| in-memory stream (`T_INFO`, `T_SCREEN`, `T_EXEC` output) | `st_*` | `stream_start()` | `wire_ack()` |
| file download (`T_GET`) | `dl_*` | `dl_start()` | `wire_ack()` |
| directory listing (`T_LIST`) | `ls_*` | `T_LIST` handler | `wire_ack()` |

The download is *not* built on `stream_start()` even though both send DATA
packets: the in-memory stream owns a pointer that must stay valid until the host
ACKs the `T_EOF`, so every caller hands it a static buffer, whereas a file is
read chunk by chunk from a handle. Two machines, one per need, keeps the capture
and info paths untouched.

`paced_poll()` (called from the message loop) releases either handle-backed
machine after 3 s of silence, so an abandoned transfer cannot leave the agent
refusing the next `T_GET`/`T_LIST`.

## The ACK accounting bug, and why the flags exist

`T_ACK` is `0x10` and `T_VERSION` is also `16`; `T_NAK` is `0x11` and `T_INFO` is
also `17`. An empty `0x10` is therefore **ambiguous**, and two real bugs came
from guessing:

1. **Deafness.** A keepalive *count* was consumed by any empty `0x10`, so a real
   `T_VERSION` after a capture was swallowed and never dispatched. Measured on
   the Pocket8086: 200 consecutive version queries ignored, answering only after
   ~111 empty ACKs drained the count. Keepalives now carry a sequence number the
   agent chooses, and only an ACK echoing one of those (`ka_seq_ring`) is
   consumed.
2. **Upload corruption — 12,036 B arriving as 24,072 B.** The host also ACKs the
   *terminal* `T_CLOSE` of a listing or download, and that ACK arrived when
   nothing was "active", so it was dispatched as a `T_VERSION` request. The reply
   landed in front of the ACK for the host's next `T_OPEN`; the host retried, the
   agent re-opened and truncated the file under a second record, and the upload
   doubled. `dl_wait`/`ls_wait` now record "a frame is out and its ACK is still
   owed", so the terminal ACK is consumed exactly once.

The rule that makes both provable: *the agent only treats an incoming `0x10` as
an ACK when it can name the frame being ACKed* — a keepalive sequence number, or
an outstanding download/listing frame, or an in-memory stream.

## A capture that was still capturing

`capture_to_file()` runs inside the `T_SCREEN` handler and used to ignore the
UART. Keepalive ACKs therefore queued until it returned, and any whose ring entry
had gone was dispatched as a real request — so the *second* capture left the
agent deaf. The loop now drains the transmitter (`tx_drain`) and polls the
receiver (`rx_poll`) once per band, and only pings when the wire has been quiet
for more than a second, so a fast capture sends none at all.

## Relative paths

The host sends relative paths (`README.TXT`) and they must land next to the
agent, not in `C:\WINDOWS`. The first attempt prefixed the module directory onto
every relative path; that truncated to nothing under Wine, where the module path
is `Z:\home\...` and exceeds any small buffer — so every open failed while DNS of
the problem pointed at the protocol. The agent now `chdir()`s to its own
directory once at start-up (`agent_dir_init()` → `fx_chdir`) and passes relative
paths through untouched: no buffer, no truncation, and `T_EXEC`'s commands run
there too, which is the directory an operator expects.

## `T_EXEC` is `WinExec`, not `system()`

`system()` returns -1 in Win16 with a valid `COMSPEC` in the environment —
measured on the QEMU bench with a six-line probe (`system_rc=-1`,
`sys1_open=-1`: the redirection never ran). Win16 has no spawn and Watcom's
`system()` is a stub. The agent therefore:

1. writes `WINX$$.BAT` = `@ECHO OFF` / `<command> > WINX$$.TMP` /
   `ECHO %ERRORLEVEL%> WINX$$.RC`;
2. launches `<COMSPEC> /C WINX$$.BAT` with `WinExec(full, SW_HIDE)`;
3. polls for `WINX$$.RC` — that file *is* "the child finished" — while pumping
   the message loop and the serial line, bounded at 60 s;
4. copies `WINX$$.TMP` into the static `execbuf` (8 KB, `EXEC_MAX`), deletes the
   three scratch files, and streams the buffer with `stream_start()`, with the
   exit code in the `T_EOF` status word.

`%ERRORLEVEL%` must be on its own line: COMMAND.COM expands it when it reads the
*next* line, so `cmd & echo %ERRORLEVEL%` on one line reports the previous
command's code.

## What it unlocked

- `host.py upload/download/dir/exec/screen` against a Windows 3.x machine.
- `host.py screen shot.rle` followed by `host.py download SHOT.RLE` — a capture
  fetched with no filesystem access at all.
- `tools/winx_mount.py` (+ `.sh`): `mountfs.py` with the device chosen for you,
  so the machine mounts like any other directory:

```bash
tools/winx_mount.sh --port /dev/ttyS0 --baud 57600 /mnt/pocket
fusermount -u /mnt/pocket
```

`RemoteFS` needed no changes: it uses `list_dir`, `pread`, `pwrite`, `truncate`,
`create_empty`, `delete`, `mkdir`, `rmdir`, `rename`, `query_version`, `quit` —
all of which the agent now serves.

## Verified

| Check | Result |
|---|---|
| `tools/winx_bench.py check` (WfWg 3.11, QEMU) | 24 checks pass |
| `tools/winx32_wine.py check` (Wine 11.22) | 24 checks pass |
| real FUSE mount + `cp` in/out, `cat`, `mv`, `rm`, `mkdir`, `rmdir` | pass |
| three captures + three execs, then `query_version()` | stays 3 |
| `test_com.py` / `xc_e2e.py` | ALL PASS / 31 passed (XFER.COM sha256 unchanged) |

Both benches compare the transferred bytes against the *guest's own filesystem*,
so "the protocol said OK" is never the evidence.
