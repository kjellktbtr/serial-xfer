# serial-xfer wire protocol

A compact, binary-safe, stop-and-wait protocol between the **host** (`host.py` /
`mountfs.py`) and the DOS **agent** (`XFER.COM`, built from `xfercom.asm`) over a
serial line. This document is the reference for anyone debugging the link or
porting the agent to another platform/compiler.

## Layers

```
serial byte stream   COM1, 9600 baud, 8 data bits, no parity, 1 stop bit (8N1)
  └─ frame           COBS(packet) + 0x00          ; 0x00 is the ONLY delimiter
       └─ packet     TYPE(1) SEQ(1) DATA(0..n) CRC16(2, big-endian)
            └─ CRC16  CRC-16/CCITT, poly 0x1021, init 0xFFFF, over TYPE+SEQ+DATA
```

The UART is driven directly (polled 8250/16550 at I/O base 0x3F8); no interrupts.

### COBS framing

[Consistent Overhead Byte Stuffing](https://en.wikipedia.org/wiki/Consistent_Overhead_Byte_Stuffing)
removes every `0x00` byte from the encoded packet, so a single `0x00` can delimit
frames unambiguously and the payload is **fully binary-safe** (files with embedded
NULs transfer fine). Overhead is 1 byte plus 1 per 254 non-zero bytes.

The receiver reads bytes until it sees a `0x00`, COBS-decodes the rest into the
packet, then validates the CRC-16 (see `read_frame` / `cobs_decode` in the agent
and `cobs_decode` / `parse_packet` in `host.py`).

### Per-packet CRC-16

`CRC-16/CCITT` (poly `0x1021`, init `0xFFFF`, no reflection, no final XOR), computed
over `TYPE SEQ DATA` and appended **big-endian**. A frame whose CRC doesn't match
is answered with `NAK` and retransmitted.

### Whole-file CRC-32

Independently of the per-packet CRC, each file carries a **CRC-32** (reflected
poly `0xEDB88320`, identical to Python's `zlib.crc32`) so a completed transfer is
verified end to end:

- **Upload (v0):** the host puts the file's CRC-32 in the final `CLOSE` DATA
  (4 bytes, big-endian). **v1 extension:** 4 more bytes follow: packed FAT time
  (2, LE) then packed FAT date (2, LE). The agent sets the file's date/time before
  closing the handle. The `CLOSE`-ACK status byte is `0` (OK) or `1` (CRC mismatch).
- **Download (v0):** the agent puts the CRC-32 of what it sent in its `CLOSE`
  (4 bytes, big-endian); the host checks it. **v1 extension:** 4 more bytes: packed
  FAT time (2, LE) then packed FAT date (2, LE). The host applies them to the local
  file with `os.utime`.

### Pacing (stop-and-wait)

The sender transmits one packet and waits for `ACK<seq>` before sending the next.
A bad per-packet CRC yields `NAK` and the sender resends (also on timeout). Because
it is strictly request/response, the polled UART never has to buffer a stream — it
stays reliable even on slow/marginal links. `SEQ` is a single byte (wraps at 256),
which is plenty for stop-and-wait.

## Protocol versioning

The host queries the agent's protocol version once at session start with
`T_VERSION` (type 16). An up-to-date agent replies `ACK` with a 1-byte payload =
version (currently `0x01`). An **old agent** falls through to the default empty
`ACK`, which the host maps to **version 0** (no date/time support). All v1
extensions are therefore backward-compatible: a v0 agent works normally, it just
doesn't carry timestamps.

## Packet types

`TYPE` is one byte. Types **1–9** are the frozen base protocol; **10–15** are the
v2 additions (delete/rename/byte-range I/O + raw screen output); **16** is the v3
version query. `ACK`/`NAK` are the agent's replies.

### Host → agent

| Type | Name   | # | DATA layout |
|------|--------|---|-------------|
| OPEN   | create/truncate a file for upload | 1  | `name` (ASCII, ≤ ~64) |
| DATA   | a file chunk (upload)             | 2  | up to 128 raw bytes |
| CLOSE  | end of upload                     | 3  | `crc32` (4 bytes, big-endian) |
| QUIT   | tell the agent to exit            | 4  | — |
| GET    | start a download                  | 5  | `name` |
| MKDIR  | create a directory                | 6  | `path` |
| LIST   | directory listing                 | 7  | `spec` (e.g. `C:\DOS\*.*`) |
| MSG    | print text on the DOS screen + CRLF | 9 | `text` |
| DEL    | delete a file                     | 10 | `name` |
| RMD    | remove a directory                | 11 | `path` |
| REN    | rename                            | 12 | `old` `\0` `new` |
| PREAD  | ranged read                       | 13 | `offset`(4, LE) `length`(2, LE) `name` |
| PWRITE | ranged write                      | 14 | `offset`(4, LE) `name` `\0` `bytes` |
| RAW    | print text on the DOS screen **verbatim** (no added CRLF) | 15 | `bytes` |
| VERSION | query protocol version (v3)        | 16 | — |

### Agent → host

| Type | Name | # | DATA layout |
|------|------|---|-------------|
| ENTRY | one directory entry (reply to LIST) | 8 | v0: `attr`(1) `size`(4, LE) `name`(ASCIIZ, ≤14) · v1: `attr`(1) `size`(4, LE) `time`(2, LE) `date`(2, LE) `name`(ASCIIZ, ≤14) |
| ACK   | acknowledge                          | 0x10 | optional payload (see below) |
| NAK   | bad CRC, please resend               | 0x11 | — |

Plus `DATA` + `CLOSE` (types 2/3) sent **agent → host** while serving a `GET`
download or a `LIST`. Every exchange is paced by an `ACK` in the other direction.

### ACK payloads

Most commands are acknowledged with an empty `ACK`. A few carry data:

- `VERSION` → `ACK` with a 1-byte **version** (`0x01` for the current agent). An
  old agent without T_VERSION support returns an empty `ACK`, which the host maps
  to version 0.
- `CLOSE` (upload) → `ACK` with a 1-byte **status** (`0` = whole-file CRC-32 OK,
  `1` = mismatch).
- `DEL` / `RMD` / `REN` / `PWRITE` → `ACK` with a 1-byte status (`0` = OK).
- `PREAD` → `ACK` whose DATA **is the bytes read** (0 bytes = EOF / open error).

## Notable details

- **Ranges are ≤128 bytes/packet.** `PREAD`/`PWRITE` move at most `CHUNK` (128)
  bytes per request; the host loops, advancing the offset, for larger reads/writes.
- **Zero-length PWRITE = truncate/create.** A `PWRITE` with no `bytes` opens (or
  creates) the file, seeks to `offset`, and issues a 0-byte DOS write, which sets
  EOF there — used for `create_empty` (offset 0) and `truncate(length)`.
- **`LIST` / `ENTRY`.** The agent enumerates `spec` with DOS `find_first`/
  `find_next` (INT 21h 4Eh/4Fh) into a Disk Transfer Area and emits one `ENTRY`
  per match: `attr` is the DOS attribute byte (bit `0x10` = directory), `size` is
  the little-endian file size, `name` is the (≤14-char) ASCIIZ 8.3 name. `.` and
  `..` are included; the host skips them.
- **Date/time (v1 only).** FAT packed format: date = `(year-1980)<<9 | month<<5 | day`,
  time = `hours<<11 | minutes<<5 | (seconds/2)`, both 16-bit little-endian. The host
  checks the negotiated version before parsing or sending these extra bytes. A v1
  `ENTRY` is 4 bytes longer than v0; the host skips date/time parsing when talking to
  a v0 agent. Mounted files show real DOS timestamps when connected to a v1 agent.
- **8.3 names.** All names are DOS 8.3 (≤12 chars). The host mangles long/illegal
  host filenames to unique upper-case 8.3 names (Windows-9x `~N` scheme).

## Worked example: `OPEN "A.TXT"`

```
packet  = 01 00 41 2E 54 58 54 <crchi> <crclo>     ; TYPE=OPEN SEQ=0 "A.TXT" CRC16
COBS    = <code...> (no 0x00 bytes remain)
frame   = COBS(packet) + 00
```
The agent decodes it, opens `A.TXT` for writing, and replies `ACK` SEQ 0
(`10 00 <crc16> 00` after COBS). The host then streams `DATA`/`CLOSE`.

## Porting the agent

To reimplement the agent on another DOS toolchain (or another platform), you need:
COBS encode/decode, CRC-16/CCITT, CRC-32 (zlib variant), a polled UART driver
(8N1 9600), and the dispatch loop above over INT 21h file/dir calls. The reference
is `xfercom.asm` (hand-written NASM, ~2 KB); `test_com.py` exercises every routine
against `host.py`, so it doubles as a conformance suite.

## Protocol v2 — the C agent (`XC.COM`)

`XC.COM` speaks everything above unchanged and reports **version 2** from
`T_VERSION`. An old host sees a v1-compatible agent; a new host talking to
`XFER.COM` sees v1 and refuses the v2 commands with a clear error. Version
matrix:

| version | agent | adds |
|---|---|---|
| 0 | any agent without `T_VERSION` | types 1–9 |
| 1 | `XFER.COM` | types 10–15 (delete/rename/ranged I/O/raw print) + date/time |
| 2 | `XC.COM` | types 17, 20–24 below (exec, screen, sector imaging, info, TSR) |
| 3 | `XC.COM` (current) | `T_REBOOT` (25) |

### New packet types (frozen: 1–16 keep their meaning)

| Type | Name | # | Direction | DATA layout |
|------|------|---|-----------|-------------|
| INFO | agent banner | 17 | host→agent | — (reply: ACK, `DATA`*, `T_EOF`) |
| EXEC | run a command | 20 | host→agent | `cmdline` NUL `flags`(1) |
| SCREEN | screen/memory capture | 21 | host→agent | `mode`(1) `arg0`(2 LE) `arg1`(2 LE) `arg2`(2 LE) |
| EOF | end of a stream | 22 | agent→host | `total`(4 LE) `status`(2 LE) |
| TSR | resident control | 23 | host→agent | `action`(1): 0 status, 1 install, 2 uninstall |
| SECTOR | absolute sector read | 24 | host→agent | `drive`(1) `flags`(1) `first`(4 LE) `count`(1) |

#### `T_EOF` (22)

Terminates every agent→host stream that is *not* a file download. `total` is
the number of payload bytes the agent sent, `status` is command-specific:

- `EXEC`: the child's exit code (bits 0–14) and bit 15 = "output truncated"
  (the agent caps captured output at 256 KB);
- everything else: `0`.

The host ACKs the `T_EOF` like any other packet and verifies `total` against
the bytes it collected, so a lost tail cannot pass silently.

#### `T_EXEC` (20)

`cmdline` is ASCII, at most 120 bytes, NUL-terminated inside the packet; the
last DATA byte is the flag byte (bit 0 = also mirror the output on the DOS
screen, bit 1 = reserved, "keep running after disconnect", not implemented).
The agent ACKs the request immediately, runs the command through `COMSPEC`, and
streams the captured stdout as `DATA` packets followed by `T_EOF(total, exit)`.

DOS has no pipes, so the child's stdout is redirected onto `XC$$.TMP` in the
current directory; the agent removes it on every path, including an aborted
stream. Note that DOS's own shell returns 0 for an unknown command ("Bad
command or filename"), so a missing command is visible only in the captured
text.

#### `T_SCREEN` (21)

- `mode 0` — the active text page: `rows*cols*2` raw bytes (character,
  attribute) straight out of video memory, so the host decides how to render.
- `mode 1` — raw memory: `arg0`=segment, `arg1`=offset, `arg2`=length (clamped
  to the 64 KB segment).
- `mode 2` — a short text report, e.g. `m03 80x25` (mode, columns × rows).

All three reply ACK, `DATA`*, `T_EOF`.

#### `T_SECTOR` (24)

One request = one 512-byte sector in v2.0. `drive` 0 = A:, `first` is a logical
sector number. The agent ACKs with a one-byte status (0 = OK, otherwise the DOS
error code), then streams the 512 bytes as `DATA` packets terminated by
`T_EOF`. Implementation note: INT 25h is called with the "do not update the
FAT" bit set and falls back to a plain read if DOS rejects it (DOSBox-X does).

#### `T_TSR` (23)

`action 0` = status, `1` = install, `2` = uninstall. The ACK carries a one-byte
status (`0` OK, `1` not resident, `2` install refused, `3` busy) and the DATA
stream describes the resident state. **Resident mode is not supported in v1**:
see `docs/wiki/xc-tsr.md` for the measured failure. `XC /R` refuses instead of
wedging the machine, and the agent tells the host to start it at the prompt.

### Porting note

`xfercom.asm` remains the reference implementation for types 1–16;
`xc.c`/`xc_*.c` is the second reference implementation and the only one with the
v2 types.

## Protocol v3 — reset on request

One addition; every v2 type keeps its meaning. `XC.COM` reports **3**.

### `T_REBOOT` (25)

| Type | Name | # | Direction | DATA layout |
|------|------|---|-----------|-------------|
| REBOOT | reset the machine | 25 | host→agent | `mode`(1): 0 = warm, 1 = cold |

The agent ACKs, drains the transmitter so the ACK has really left the UART, prints
the request on the DOS screen and then resets (`INT 19h` for warm, a keyboard-
controller reset for cold). Useful when the target has booted into something that
does not run the agent: reset it and let `AUTOEXEC.BAT` bring the agent back up.

The host should not wait for the ACK to be reliable — the machine may reset first.
`Link.reboot(cold=False, wait=True)` tolerates a missing ACK and then polls
`T_VERSION` until the agent answers again (`Link.wait_for_agent`).

### Receive-side timeouts (v3 behaviour, not a wire change)

From v3 the agent never blocks forever on the wire:

- `read_frame_to(ticks)` gives up after roughly 220 ms of silence and returns
  "nothing" (0 = timeout, -1 = operator pressed Q);
- `send_packet_wait_far()` therefore retransmits up to `MAX_RETRY` (10) times and
  then returns to idle, so a host that dies mid-stream costs the agent ~2 s
  instead of wedging it;
- the operator's **Q** key is still checked on every wait.

That matters in practice: abandoning a stream (closing the host, Ctrl-C) used to
leave the agent waiting for an ACK nobody would send, and the next session read
garbage. With the timeout the agent recovers on its own.
