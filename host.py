#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 Kjell Kristian Grane Torgersen
"""Host side of the serial file-transfer protocol.

Talks to the DOS agent (the XFER.COM built from xfercom.asm) over a byte stream
(a real serial port, or an emulator's Unix/TCP socket).  Provides:
  * COBS framing + CRC-16/CCITT
  * an ack/nak send-and-wait link
  * DOS 8.3 upper-case filename mangling with Windows-9x "~N" collision avoidance
  * recursive directory upload and single-file download

Wire format (see PROTOCOL.md / xfercom.asm):
  frame  = COBS(packet) + 0x00
  packet = TYPE(1) SEQ(1) DATA(..) CRC16(2 big-endian over TYPE+SEQ+DATA)
"""

from __future__ import annotations

import contextlib
import datetime
import os
import socket
import sys
import time
import zlib
from collections import deque
from pathlib import Path
from typing import TYPE_CHECKING, Protocol, Self

if TYPE_CHECKING:
    from collections.abc import Callable

try:
    from tqdm import tqdm  # optional: progress bars
except ImportError:  # pragma: no cover
    tqdm = None


class Transport(Protocol):
    """Byte-stream endpoint the `Link` drives (serial port or emulator socket)."""

    def send(self, data: bytes) -> None: ...
    def read_until(self, term: bytes, timeout: float = ...) -> bytes: ...


T_OPEN, T_DATA, T_CLOSE, T_QUIT, T_GET = 1, 2, 3, 4, 5
T_MKDIR, T_LIST, T_ENTRY, T_MSG = 6, 7, 8, 9
T_DEL, T_RMD, T_REN, T_PREAD, T_PWRITE = 10, 11, 12, 13, 14  # protocol v2
T_RAW = 15  # print DATA verbatim on the target (host owns the line endings)
T_VERSION = 16  # query agent protocol version; ACK payload = version byte (0=legacy)
# protocol v2 (XC.COM only; see PROTOCOL.md)
T_INFO = 17  # agent banner: DATA stream + T_EOF
T_EXEC = 20  # run a command: cmdline NUL flags -> ACK, DATA*, T_EOF(total, exit)
T_SCREEN = 21  # screen/memory capture: mode a0 a1 a2 -> ACK, DATA*, T_EOF
T_EOF = 22  # end of an agent->host stream: total(4 LE) status(2 LE)
T_TSR = 23  # resident mode: action(1) -> ACK(status), DATA*, T_EOF
T_SETTIME = 26  # set the target's clock: year(2 LE) mo d h mi s -> ACK(status)
T_REEXEC = 27   # replace the WINX agent with a new build: name -> ACK
T_LOAD = 28     # trampoline: upload machine code (<=512 B) -> ACK(status)
T_CALL = 29     # trampoline: run it, max frames(1) -> ACK, then a frame count
#   26 is the first number above the frozen ranges.  23/24/25 are TSR, sector
#   imaging and reboot, which WINX deliberately does not implement, and an agent
#   that does not know 26 NAKs it -- which is exactly how a capability probe
#   should answer.
T_SECTOR = 24  # raw sector read: drive flags first(4 LE) count -> ACK, stream
T_REBOOT = 25  # reset the machine: mode(1) 0 = warm, 1 = cold (protocol 3)
T_ACK, T_NAK = 0x10, 0x11

EOF_TRUNC = 0x8000  # T_EOF status bit: output was truncated by the agent

CHUNK = 128  # file bytes per DATA packet (also the v2 pread/pwrite span)

# WHY A HOST-SIDE PACE EXISTS
# ---------------------------
# The agent is a POLLING program, and on a real 8086 under Windows 3.0 it only
# gets the CPU when Windows schedules it.  At 9600 a byte takes 1.04 ms and the
# 16550 FIFO holds 16 bytes = ~16 ms of slack, so a normal desktop interruption
# is harmless -- but a byte that arrives while the agent is inside a DOS call is
# lost for good.
#
# Measured on the Pocket8086 (Windows 3.00, real mode, 8086): a 23 KB upload
# reached "Received 93089 B, Packets in 805, bad CRC 70" and then wedged, while
# the agent kept answering T_INFO.  The host was simply sending frames faster
# than the target could consume them.  The same file had uploaded in 31 s
# earlier under identical settings, which is what a race looks like.
#
# `Link(pace=...)` inserts that pause between packets.  It costs throughput
# only where it is needed, and the emulator benches leave it at 0.
DEFAULT_PACE = 0.0
# A real serial port at a slow speed is a polling agent on vintage hardware:
# 20 ms between packets is ~1.6 KB/s of theoretical ceiling at 9600, which is
# above what this class of machine can consume anyway.
DEFAULT_PACE_REAL = 0.02

# Transfer-time estimate: 9600 baud 8N1 = 960 B/s raw; COBS/CRC/ACK/turnaround
# overhead drops the effective rate to ~800 B/s.
EFFECTIVE_BPS = 800
PER_FILE_OVERHEAD_S = 0.5  # OPEN/MKDIR/CLOSE handshakes per file
SCREEN_W = 80
LINE_W = SCREEN_W - 1  # stay one short of 80 so the live line never auto-wraps


def est_secs(size: int) -> float:
    return size / EFFECTIVE_BPS + PER_FILE_OVERHEAD_S


def fmt_dur(secs: float) -> str:
    secs = int(secs + 0.5)
    return f"{secs // 60}:{secs % 60:02d}"


def middle_truncate(s: str, width: int) -> str:
    """Shorten `s` to `width` chars, eliding the middle with '...'."""
    if len(s) <= width:
        return s
    if width <= 3:
        return s[:width]
    keep = width - 3
    left = (keep + 1) // 2
    right = keep - left
    return s[:left] + "..." + (s[-right:] if right else "")


NAME_W = 42  # filename+path field on the live line


def progress_line(name: str, size: int, done_bytes: int, total_bytes: int) -> str:
    """A fixed `LINE_W`-char status line for the target screen:
    name+path (NAME_W, middle-elided) | size in k | total ETA as M:SS | a [bar]
    with the total percentage centred in it."""
    pct = (100.0 * done_bytes / total_bytes) if total_bytes else 100.0
    eta = max(0.0, (total_bytes - done_bytes) / EFFECTIVE_BPS)
    kb = round(size / 1024)
    prefix = f"{middle_truncate(name, NAME_W):<{NAME_W}} {kb:>5}k {fmt_dur(eta):>7} "
    bar_w = max(8, LINE_W - len(prefix))
    inner = bar_w - 2
    filled = round(pct / 100.0 * inner)
    bar = list("#" * filled + " " * (inner - filled))
    pct_s = f"{pct:.0f}%"
    start = max(0, (inner - len(pct_s)) // 2)
    bar[start : start + len(pct_s)] = list(pct_s)
    line = prefix + "[" + "".join(bar)[:inner] + "]"
    return line[:LINE_W].ljust(LINE_W)


def crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def crc32_be(crc: int) -> bytes:
    return bytes(
        [(crc >> 24) & 0xFF, (crc >> 16) & 0xFF, (crc >> 8) & 0xFF, crc & 0xFF]
    )


def epoch_to_fat(mtime: float) -> tuple[int, int]:
    """Convert a POSIX epoch timestamp to (fat_date, fat_time) 16-bit LE words.
    DOS stores local time in FAT format.  Returns (0, 0) on any conversion error."""
    try:
        dt = datetime.datetime.fromtimestamp(mtime)
        year = max(0, dt.year - 1980)
        fat_date = (year << 9) | (dt.month << 5) | dt.day
        fat_time = (dt.hour << 11) | (dt.minute << 5) | (dt.second // 2)
        return fat_date & 0xFFFF, fat_time & 0xFFFF
    except (OSError, OverflowError, ValueError):
        return 0, 0


def fat_to_epoch(fat_date: int, fat_time: int) -> float | None:
    """Convert FAT (fat_date, fat_time) words to a POSIX epoch float, or None
    when the date/time is zero (unset) or otherwise invalid."""
    if fat_date == 0 and fat_time == 0:
        return None
    year = 1980 + (fat_date >> 9)
    month = max(1, (fat_date >> 5) & 0x0F)
    day = max(1, fat_date & 0x1F)
    hours = min(23, fat_time >> 11)
    minutes = min(59, (fat_time >> 5) & 0x3F)
    seconds = min(58, (fat_time & 0x1F) * 2)
    try:
        dt = datetime.datetime(year, month, day, hours, minutes, seconds)
        return dt.timestamp()
    except (ValueError, OSError, OverflowError):
        return None


# ---------------------------------------------------------------------------
# COBS + CRC
# ---------------------------------------------------------------------------
def cobs_encode(data: bytes) -> bytes:
    out = bytearray()
    code_i = 0
    out.append(0)  # placeholder for first code
    code = 1
    for b in data:
        if b == 0:
            out[code_i] = code
            code_i = len(out)
            out.append(0)
            code = 1
        else:
            out.append(b)
            code += 1
            if code == 0xFF:
                out[code_i] = code
                code_i = len(out)
                out.append(0)
                code = 1
    out[code_i] = code
    return bytes(out)


def cobs_decode(data: bytes) -> bytes:
    out = bytearray()
    rp = 0
    n = len(data)
    while rp < n:
        code = data[rp]
        rp += 1
        for _ in range(1, code):
            if rp < n:
                out.append(data[rp])
                rp += 1
        if code < 0xFF and rp < n:
            out.append(0)
    return bytes(out)


def crc16(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = (
                ((crc << 1) ^ 0x1021) & 0xFFFF
                if (crc & 0x8000)
                else (crc << 1) & 0xFFFF
            )
    return crc & 0xFFFF


def make_frame(ptype: int, seq: int, data: bytes = b"") -> bytes:
    pkt = bytes([ptype, seq]) + data
    crc = crc16(pkt)
    pkt += bytes([(crc >> 8) & 0xFF, crc & 0xFF])
    return cobs_encode(pkt) + b"\x00"


def parse_packet(frame_no_delim: bytes) -> tuple[int, int, bytes] | None:
    """Return (type, seq, data) or None if CRC/length is bad."""
    pkt = cobs_decode(frame_no_delim)
    if len(pkt) < 4:
        return None
    body, got = pkt[:-2], (pkt[-2] << 8) | pkt[-1]
    if crc16(body) != got:
        return None
    return body[0], body[1], body[2:]


# ---------------------------------------------------------------------------
# DOS 8.3 filename mangling (upper-case + Windows-9x ~N collision avoidance)
# ---------------------------------------------------------------------------
_OK = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'()-@^_`{}~")


def _clean(part: str) -> str:
    return "".join(c if c.upper() in _OK else "_" for c in part.upper())


def to_83(name: str, taken: set[str]) -> str:
    """Map an arbitrary filename to a unique upper-case DOS 8.3 name.

    `taken` is the set of names already used in the target directory; the
    chosen name is added to it.  Long/colliding names get a `~N` numeric tail
    exactly like Windows 9x short-name generation.
    """
    # Windows uses the last dot for the extension; a name that is only dots
    # (or has no interior dot) has no extension.
    if "." in name.strip("."):
        raw_base, _, raw_ext = name.rpartition(".")
    else:
        raw_base, raw_ext = name, ""
    ext = _clean(raw_ext)[:3]
    base = _clean(raw_base) or "_"

    def assemble(b: str) -> str:
        return f"{b}.{ext}" if ext else b

    cand = assemble(base[:8])
    if len(base) <= 8 and cand not in taken:
        taken.add(cand)
        return cand
    # Need shortening / disambiguation: BASE~N.EXT
    n = 1
    while True:
        tail = f"~{n}"
        cand = assemble(base[: 8 - len(tail)] + tail)
        if cand not in taken:
            taken.add(cand)
            return cand
        n += 1


# ---------------------------------------------------------------------------
# Transfer jobs + report
# ---------------------------------------------------------------------------
class _Job:
    """One file to move; carries its retry state so it can be requeued."""

    def __init__(
        self, kind: str, local: Path, dos_path: str, size: int | None = None,
        mtime: float | None = None
    ) -> None:
        self.kind = kind  # "up" or "down"
        self.local = Path(local)
        self.dos_path = dos_path
        self.size = size  # bytes, if known up front (for the summary/estimate)
        self.mtime = mtime  # POSIX epoch from directory listing, if known
        self.attempts = 0
        self.last_error: str | None = None

    @property
    def label(self) -> str:
        return (
            f"{self.local} -> {self.dos_path}"
            if self.kind == "up"
            else f"{self.dos_path} -> {self.local}"
        )

    def run(
        self, link: Link, on_chunk: Callable[[int], None] | None = None
    ) -> tuple[int, float]:
        t0 = time.monotonic()
        if self.kind == "up":
            n = link.upload_file_once(self.local, self.dos_path, on_chunk)
        else:
            n = link.download_file_once(self.dos_path, self.local, on_chunk)
        return n, time.monotonic() - t0


class TransferReport:
    """Collects per-file results and renders a human-readable report."""

    def __init__(self) -> None:
        self.ok: list[tuple[_Job, int, float]] = []
        self.pending: list[_Job] = []

    def record_ok(self, job: _Job, nbytes: int, secs: float) -> None:
        self.ok.append((job, nbytes, secs))

    def record_pending(self, jobs: list[_Job]) -> None:
        self.pending = list(jobs)

    def render(self) -> str:
        lines = [
            "=== transfer report ===",
            f"{'file -> target':52} {'bytes':>9} {'time':>7} {'KB/s':>7} {'try':>3}",
        ]
        tot_b = tot_t = 0.0
        for job, nbytes, secs in self.ok:
            kbs = (nbytes / secs / 1024.0) if secs > 0 else 0.0
            tot_b += nbytes
            tot_t += secs
            lines.append(
                f"{job.label[:52]:52} {nbytes:>9} {secs:>6.2f}s {kbs:>7.1f} "
                f"{job.attempts + 1:>3}"
            )
        ov = (tot_b / tot_t / 1024.0) if tot_t > 0 else 0.0
        lines.append(
            f"  totals: {len(self.ok)} ok, {int(tot_b)} bytes, {tot_t:.2f}s, "
            f"{ov:.1f} KB/s avg"
        )
        if self.pending:
            lines.append(f"  PENDING (interrupted, {len(self.pending)} not completed):")
            lines.extend(
                f"    {job.label[:60]:60} tries={job.attempts} "
                f"last_error={job.last_error}"
                for job in self.pending
            )
        lines.append("  renamed target structure:")
        lines.extend(f"    {job.local}  ->  {job.dos_path}" for job, _, _ in self.ok)
        return "\n".join(lines)


# ---------------------------------------------------------------------------
# Link: send a packet, wait for ACK<seq> (resend on NAK / timeout)
# ---------------------------------------------------------------------------
class Link:
    def __init__(
        self, transport: Transport, retries: int = 5, timeout: float = 3.0,
        observer: Callable[[str, str], None] | None = None,
        pace: float = 0.0,
    ) -> None:
        self.t = transport
        self.retries = retries
        self.timeout = timeout
        # PAUSE BETWEEN PACKETS, for real hardware (see the note below).
        # Zero by default, so the emulator benches -- where the agent is never
        # descheduled -- are unaffected.
        self.pace = pace
        self.seq = 0
        self.proto_version = 0  # set by query_version()
        self.observer = observer  # optional(event, message) callback; see mountgui.LinkStatus

    def query_version(self) -> int:
        """Ask the agent its protocol version.  An old agent without T_VERSION
        support returns an empty ACK, which maps to version 0 (no date/time).
        Sets and returns self.proto_version."""
        try:
            rdata = self.xact(T_VERSION)
            self.proto_version = rdata[0] if rdata else 0
        except OSError:
            self.proto_version = 0
        return self.proto_version

    def _read_frame(self) -> bytes | None:
        raw = self.t.read_until(b"\x00", timeout=self.timeout)
        if not raw.endswith(b"\x00"):
            return None
        return raw[:-1]

    def xact(self, ptype: int, data: bytes = b"") -> bytes:
        """Send one packet and wait for its ACK; returns the ack data (or raises)."""
        seq = self.seq & 0xFF
        frame = make_frame(ptype, seq, data)
        for _ in range(self.retries):
            if self.pace:
                time.sleep(self.pace)
            self.t.send(frame)
            resp = self._read_frame()
            if resp is None:
                if self.observer:
                    self.observer("timeout", "")
                continue
            parsed = parse_packet(resp)
            if parsed is None:
                if self.observer:
                    self.observer("timeout", "")
                continue
            rtype, rseq, rdata = parsed
            if rtype == T_ACK and rseq == seq:
                self.seq += 1
                if self.observer:
                    self.observer("ack", "")
                return rdata
            if rtype == T_NAK and rseq == seq:
                if self.observer:
                    self.observer("nak", "")
            # NAK or stale ack -> resend
        if self.observer:
            self.observer("fail", f"no ACK for packet type {ptype} seq {seq}")
        raise OSError(f"no ACK for packet type {ptype} seq {seq}")

    def mkdir(self, dos_path: str) -> None:
        self.xact(T_MKDIR, dos_path.encode("ascii"))

    def message(self, text: str) -> None:
        """Show `text` on the DOS target's screen (the agent just prints it)."""
        self.xact(T_MSG, text.encode("ascii", "replace")[:120])

    def raw(self, data: bytes) -> None:
        """Print `data` verbatim on the target (host owns the line endings)."""
        self.xact(T_RAW, data[: SCREEN_W + 2])

    # --- protocol v2: delete / rename / byte-range I/O ----------------------
    @staticmethod
    def _status_ok(ack: bytes) -> bool:
        return not ack or ack[0] == 0

    def delete(self, path: str) -> None:
        if not self._status_ok(self.xact(T_DEL, path.encode("ascii"))):
            raise OSError(f"delete failed: {path}")

    def rmdir(self, path: str) -> None:
        if not self._status_ok(self.xact(T_RMD, path.encode("ascii"))):
            raise OSError(f"rmdir failed: {path}")

    def rename(self, old: str, new: str) -> None:
        payload = old.encode("ascii") + b"\x00" + new.encode("ascii")
        if not self._status_ok(self.xact(T_REN, payload)):
            raise OSError(f"rename failed: {old} -> {new}")

    def pread(self, path: str, offset: int, length: int) -> bytes:
        """Read `length` bytes from `offset`, looping ≤CHUNK-byte spans; a short
        or empty reply means EOF."""
        name = path.encode("ascii")
        out = bytearray()
        while len(out) < length:
            want = min(CHUNK, length - len(out))
            off = offset + len(out)
            req = off.to_bytes(4, "little") + want.to_bytes(2, "little") + name
            data = self.xact(T_PREAD, req)
            out += data
            if len(data) < want:  # short read -> EOF
                break
        return bytes(out)

    def pwrite(self, path: str, offset: int, data: bytes) -> int:
        """Write `data` at `offset` in ≤CHUNK-byte spans.  An empty `data` sends a
        single zero-length write, which on DOS sets EOF at `offset`
        (truncate / create-empty)."""
        name = path.encode("ascii")
        i = 0
        while True:
            chunk = data[i : i + CHUNK]
            req = (offset + i).to_bytes(4, "little") + name + b"\x00" + chunk
            if not self._status_ok(self.xact(T_PWRITE, req)):
                raise OSError(f"pwrite failed at {offset + i}: {path}")
            i += len(chunk)
            if i >= len(data):
                break
        return len(data)

    def truncate(self, path: str, length: int) -> None:
        self.pwrite(path, length, b"")

    def create_empty(self, path: str) -> None:
        self.pwrite(path, 0, b"")

    # --- protocol v2: streams terminated by T_EOF (XC.COM agent) ------------
    def _need_v2(self, what: str) -> None:
        if self.proto_version < 2:
            raise OSError(f"{what} needs agent protocol v2 (XL.COM); "
                          f"this agent reported v{self.proto_version}")

    def read_stream(self) -> tuple[bytes, int]:
        """Collect an agent->host stream: ACK every DATA until T_EOF arrives.
        Returns (payload, status) where status is the T_EOF status word (the
        child's exit code for exec, bit 15 = truncated)."""
        out = bytearray()
        while True:
            resp = self._read_frame()
            parsed = parse_packet(resp) if resp else None
            if parsed is None:
                raise OSError("timeout/garbage while reading an agent stream")
            rtype, rseq, rdata = parsed
            if rtype == T_DATA:
                out += rdata
                self.t.send(make_frame(T_ACK, rseq))
            elif rtype == T_EOF:
                total = int.from_bytes(rdata[0:4], "little") if len(rdata) >= 4 else 0
                status = int.from_bytes(rdata[4:6], "little") if len(rdata) >= 6 else 0
                self.t.send(make_frame(T_ACK, rseq))
                if total != len(out):
                    raise OSError(f"stream length mismatch: {len(out)} of {total} bytes")
                return bytes(out), status
            elif rtype == T_CLOSE:      # some agents terminate with CLOSE
                self.t.send(make_frame(T_ACK, rseq))
                return bytes(out), 0
            else:
                self.t.send(make_frame(T_ACK, rseq))

    def info(self) -> str:
        """Agent identity banner (build, port, baud, protocol, DOS version)."""
        self._need_v2("info")
        self.xact(T_INFO)
        data, _ = self.read_stream()
        return data.decode("ascii", "replace")

    def setclock(self, when: datetime.datetime | None = None) -> int:
        """Set the target's clock from a datetime (default: now, local time).

        Returns the agent's status byte: 0 both stored, 1 date refused,
        2 time refused, 3 both refused.  The platform validates -- DOS will not
        accept 02-30 -- so a refusal means nothing was stored for that field."""
        if when is None:
            when = datetime.datetime.now()  # noqa: DTZ005 - the target's clock is local
        payload = (when.year & 0xFFFF).to_bytes(2, "little") + bytes([
            when.month & 0xFF, when.day & 0xFF,
            when.hour & 0xFF, when.minute & 0xFF, min(when.second, 59) & 0xFF,
        ])
        st = self.xact(T_SETTIME, payload)
        return st[0] if st else 0

    def reexec(self, new_name: str) -> None:
        """Ask a WINX agent to replace itself with `new_name` and restart.

        The agent writes a batch file that waits for its own EXE to be released,
        renames `new_name` over it and runs it, then quits.  The ACK means the
        hand-over has STARTED; the agent may already be gone by the time it
        arrives, so callers should wait for the fresh agent's start-up ACK
        rather than another reply from this one.
        """
        self.xact(T_REEXEC, new_name.encode("ascii")[:12])

    # What T_LOAD's status byte means.  Status 2 is the interesting one: it is a
    # property of the Windows, not of the request, and the two need different
    # things from the operator.
    TRAMP_STATUS = {
        0: "loaded -- this block will run",
        1: "the agent has no 512-byte block to spare",
        2: "this Windows cannot run uploaded code (real mode can; "
           "protected mode cannot)",
    }

    def tramp_load(self, code: bytes) -> int:
        """Upload a trampoline block (machine code, <=512 B).  Returns status."""
        st = self.xact(T_LOAD, code)
        return st[0] if st else 0

    def tramp_call(self, max_frames: int = 1) -> int:
        """Run the loaded block; returns the frame count it reported.

        The block holds the CPU for its whole run, so the reply comes as a
        separate message after the ACK.  A silent link here means the block did
        not return -- there is no watchdog on an 8086, so that needs a human.
        """
        self.xact(T_CALL, bytes([max_frames & 0xFF]))
        resp = self._read_frame()
        if resp is None:
            raise OSError("the trampoline block did not return")
        parsed = parse_packet(resp)
        if parsed is None:
            raise OSError("garbled reply from the trampoline")
        _rtype, _rseq, rdata = parsed
        self.t.send(make_frame(T_ACK, _rseq))
        return int.from_bytes(rdata[0:2], "little") if len(rdata) >= 2 else 0

    def exec(self, cmd: str, flags: int = 0) -> tuple[bytes, int]:
        """Run `cmd` on the target. Returns (captured stdout, exit code)."""
        self._need_v2("exec")
        payload = cmd.encode("ascii", "replace")[:120] + b"\x00" + bytes([flags & 0xFF])
        self.xact(T_EXEC, payload)
        return self.read_stream()

    def screen(self, mode: int = 0, arg0: int = 0, arg1: int = 0,
               arg2: int = 0) -> tuple[bytes, int]:
        """Capture the screen (mode 0), a memory range (mode 1) or the geometry
        report (mode 2).  Returns (payload, status)."""
        self._need_v2("screen")
        req = bytes([mode & 0xFF]) + (arg0 & 0xFFFF).to_bytes(2, "little") \
            + (arg1 & 0xFFFF).to_bytes(2, "little") + (arg2 & 0xFFFF).to_bytes(2, "little")
        self.xact(T_SCREEN, req)
        return self.read_stream()

    def sector(self, drive: int, first: int, count: int = 1) -> bytes:
        """Read `count` 512-byte sectors starting at logical sector `first`
        (drive 0 = A:).  The agent returns one sector per request in v2.0."""
        self._need_v2("sector imaging")
        out = bytearray()
        for i in range(count):
            req = bytes([drive & 0xFF, 0]) + (first + i).to_bytes(4, "little") + b"\x01"
            st = self.xact(T_SECTOR, req)
            if st and st[0] != 0:
                raise OSError(f"sector {first + i} read failed (DOS error {st[0]})")
            data, _ = self.read_stream()
            out += data
        return bytes(out)

    def reboot(self, cold: bool = False, wait: bool = True,
               timeout: float = 90.0) -> bool:
        """Reset the target.  Returns True when the agent answers again (it
        re-runs its AUTOEXEC entry), False on timeout.  `wait=False` just sends
        the request -- the usual case when the AUTOEXEC line starts the agent."""
        self._need_v3("reboot")
        try:
            self.xact(T_REBOOT, bytes([1 if cold else 0]))
        except OSError:
            pass                      # the machine may reset before the ACK lands
        if not wait:
            return True
        return self.wait_for_agent(timeout=timeout)

    def _need_v3(self, what: str) -> None:
        if self.proto_version < 3:
            raise OSError(f"{what} needs agent protocol v3; this agent "
                          f"reported v{self.proto_version}")

    def wait_for_agent(self, timeout: float = 90.0, interval: float = 1.0) -> bool:
        """Poll T_VERSION until the agent answers again (e.g. after a reboot).
        Works for v1+ agents; v0 agents also answer, just with an empty ACK."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                if self.query_version() >= 1:
                    return True
            except OSError:
                pass
            time.sleep(interval)
        return False

    def tsr(self, action: int = 0) -> tuple[int, str]:
        """Resident-mode control: 0 = status, 1 = install, 2 = uninstall.
        Returns (status byte, description)."""
        self._need_v2("resident mode")
        st = self.xact(T_TSR, bytes([action & 0xFF]))
        data, _ = self.read_stream()
        return (st[0] if st else 0), data.decode("ascii", "replace")

    # single-attempt primitives (raise on any failure incl. whole-file CRC) ---
    def upload_file_once(
        self, local: Path, dos_path: str, on_chunk: Callable[[int], None] | None = None
    ) -> int:
        """Upload one file to `dos_path` (back-slash DOS path).  Creates parent
        directories first, then OPEN/DATA*/CLOSE; verifies the whole-file CRC-32
        via the CLOSE-ACK status byte.  Returns bytes sent; raises on mismatch.
        `on_chunk(n)` is called after each DATA packet (for progress bars)."""
        data = Path(local).read_bytes()
        parts = dos_path.split("\\")
        cum = ""
        for p in parts[:-1]:  # mkdir each parent (idempotent)
            cum = (cum + "\\" + p) if cum else p
            self.mkdir(cum)
        self.xact(T_OPEN, dos_path.encode("ascii"))
        try:
            for i in range(0, len(data), CHUNK):
                chunk = data[i : i + CHUNK]
                self.xact(T_DATA, chunk)
                if on_chunk:
                    on_chunk(len(chunk))
        except OSError:
            # Release the upload record before giving up.  A record left latched
            # holds a file handle AND one of the agent's four slots; four of
            # those and every later T_OPEN is refused.  (The agent also reclaims
            # stale records after 15 s, but a retry from this process would hit
            # the refusal first.)  Best effort: the link may be the problem.
            with contextlib.suppress(OSError):
                self.xact(T_CLOSE, b"\0\0\0\0")
            raise
        close_payload = crc32_be(crc32(data))
        if self.proto_version >= 1:
            # Append the local file's mtime as FAT date/time (v1 extended CLOSE)
            fat_date, fat_time = epoch_to_fat(Path(local).stat().st_mtime)
            close_payload += bytes(
                [fat_time & 0xFF, (fat_time >> 8) & 0xFF,
                 fat_date & 0xFF, (fat_date >> 8) & 0xFF]
            )
        status = self.xact(T_CLOSE, close_payload)
        if not status or status[0] != 0:
            raise OSError(f"whole-file CRC mismatch on {dos_path}")
        return len(data)

    def download_file_once(
        self,
        remote_path: str,
        local: Path,
        on_chunk: Callable[[int], None] | None = None,
    ) -> int:
        """Download one file; verify the whole-file CRC-32 from its CLOSE.
        `on_chunk(n)` is called after each received DATA packet."""
        self.xact(T_GET, remote_path.encode("ascii"))
        out = bytearray()
        expected = None
        dl_mtime: float | None = None
        while True:
            resp = self._read_frame()
            parsed = parse_packet(resp) if resp else None
            if parsed is None:
                raise OSError(f"timeout/garbage during download of {remote_path}")
            rtype, rseq, rdata = parsed
            if rtype == T_DATA:
                out += rdata
                self.t.send(make_frame(T_ACK, rseq))
                if on_chunk:
                    on_chunk(len(rdata))
            elif rtype == T_CLOSE:
                if len(rdata) >= 4:
                    expected = int.from_bytes(rdata[:4], "big")
                if self.proto_version >= 1 and len(rdata) >= 8:
                    # v1 extended CLOSE: time(2 LE) + date(2 LE) after crc32
                    fat_time = int.from_bytes(rdata[4:6], "little")
                    fat_date = int.from_bytes(rdata[6:8], "little")
                    dl_mtime = fat_to_epoch(fat_date, fat_time)
                self.t.send(make_frame(T_ACK, rseq))
                break
        if expected is not None and crc32(bytes(out)) != expected:
            raise OSError(f"whole-file CRC mismatch on {remote_path}")
        Path(local).parent.mkdir(parents=True, exist_ok=True)
        Path(local).write_bytes(bytes(out))
        if dl_mtime is not None:
            os.utime(local, (dl_mtime, dl_mtime))
        return len(out)

    def list_dir(self, spec: str) -> list[tuple[str, int, int, float | None]]:
        """Enumerate a DOS directory; returns [(name, attr, size, mtime), ...].
        mtime is a POSIX epoch float (None when the agent does not send dates,
        or when the date is zero/invalid)."""
        self.xact(T_LIST, spec.encode("ascii"))
        out: list[tuple[str, int, int, float | None]] = []
        while True:
            resp = self._read_frame()
            parsed = parse_packet(resp) if resp else None
            if parsed is None:
                break
            rtype, rseq, rdata = parsed
            if rtype == T_ENTRY:
                self.t.send(make_frame(T_ACK, rseq))
                attr = rdata[0] if rdata else 0
                size = int.from_bytes(rdata[1:5], "little") if len(rdata) >= 5 else 0
                if self.proto_version >= 1 and len(rdata) >= 9:
                    # v1 layout: attr(1) size(4) time(2 LE) date(2 LE) name
                    fat_time = int.from_bytes(rdata[5:7], "little")
                    fat_date = int.from_bytes(rdata[7:9], "little")
                    mtime = fat_to_epoch(fat_date, fat_time)
                    name = rdata[9:].split(b"\x00")[0].decode("ascii", "replace")
                else:
                    # v0 layout: attr(1) size(4) name
                    mtime = None
                    name = rdata[5:].split(b"\x00")[0].decode("ascii", "replace")
                out.append((name, attr, size, mtime))
            elif rtype == T_CLOSE:
                self.t.send(make_frame(T_ACK, rseq))
                break
        return out

    @staticmethod
    def _dir_norm(path: str) -> str:
        """Normalise a user path to a directory prefix: '/'->'\\', a bare drive
        'A:' -> 'A:\\' (root)."""
        p = path.replace("/", "\\")
        if p.endswith(":"):
            p += "\\"
        return p

    def print_dir(self, path: str, recursive: bool = False) -> None:
        """List a remote directory DOS-style (like `dir`, or `dir /s` when
        recursive).  `path` may be '' (current dir), a drive ('A:'), or a path
        ('C:\\DOS'); a spec already containing * / ? is used verbatim."""
        if any(c in path for c in "*?"):
            spec, dir_path = path, path.rsplit("\\", 1)[0] if "\\" in path else ""
            self._dir_one(dir_path, spec, recursive)
            return
        self._dir_one(self._dir_norm(path), None, recursive)

    def _dir_one(self, dir_path: str, spec: str | None, recursive: bool) -> None:
        if spec is None:
            sep = "" if (not dir_path or dir_path.endswith(("\\", ":"))) else "\\"
            spec = f"{dir_path}{sep}*.*"
        print(f"\n Directory of {dir_path or '.'}\n")
        nfiles = nbytes = 0
        subdirs: list[str] = []
        def _fmt_date(mtime: float | None) -> str:
            if mtime is None:
                return ""
            return datetime.datetime.fromtimestamp(mtime).strftime("%Y-%m-%d %H:%M")

        for name, attr, size, mtime in self.list_dir(spec):
            if name in (".", ".."):
                continue
            if attr & 0x10:
                print(f"{name:<22}{'<DIR>':>10} {_fmt_date(mtime)}")
                join = "" if dir_path.endswith(("\\", ":")) else "\\"
                subdirs.append(f"{dir_path}{join}{name}")
            else:
                print(f"{name:<22}{size:>10} {_fmt_date(mtime)}")
                nfiles += 1
                nbytes += size
        print(f"   {nfiles} file(s)  {nbytes} bytes  {len(subdirs)} dir(s)")
        if recursive:
            for sd in subdirs:
                self._dir_one(sd, None, True)

    def _safe_raw(self, data: bytes) -> None:
        """Best-effort verbatim push to the target screen (never fatal)."""
        with contextlib.suppress(OSError):
            self.raw(data)

    def _summary(self, jobs: list[_Job]) -> int:
        """Print the full transfer summary on the host and send a screen-fitted
        copy (≤24 lines, ≤LINE_W chars) to the target.  Returns total bytes."""
        rows = [(str(j.dos_path), j.size) for j in jobs]
        total = sum(sz for _, sz in rows if sz is not None)

        def _sz(sz: int | None) -> tuple[str, str]:
            if sz is None:
                return ("?", "~?")
            return (str(sz), f"~{fmt_dur(est_secs(sz))}")

        print("=== transfer summary ===")
        print(f"{'file':<44}{'bytes':>10}{'est':>8}")
        for name, sz in rows:
            s, e = _sz(sz)
            print(f"{name:<44}{s:>10}{e:>8}")
        print(f"  total: {len(rows)} files, {total} bytes, ~{fmt_dur(est_secs(total))}")

        # Target screen: fixed columns (name 60 | bytes 9 | est 6) = 79 chars, no '~'.
        namew = 60

        def _row(name: str, sz: int | None) -> str:
            s = str(sz) if sz is not None else "?"
            e = fmt_dur(est_secs(sz)) if sz is not None else "?"
            return f"{middle_truncate(name, namew):<{namew}}  {s:>9}  {e:>6}"

        tot_est = fmt_dur(est_secs(total))
        header = f"Transfer: {len(rows)} files, {total} bytes, est {tot_est}"
        lines = [
            middle_truncate(
                header,
                LINE_W,
            ),
            f"{'file':<{namew}}  {'bytes':>9}  {'est':>6}",
        ]
        maxrows = 18
        if len(rows) <= maxrows:
            lines += [_row(n, s) for n, s in rows]
        else:
            head, tail = maxrows // 2, maxrows - maxrows // 2 - 1
            lines += [_row(n, s) for n, s in rows[:head]]
            lines.append(f"  ... ({len(rows) - head - tail} more files) ...")
            lines += [_row(n, s) for n, s in rows[-tail:]]
        for ln in lines:
            self._safe_raw(ln.encode("ascii", "replace") + b"\r\n")
        return total

    # retry-forever driver ----------------------------------------------------
    def run_queue(
        self, jobs: list[_Job], report: TransferReport, progress: bool = True
    ) -> None:
        """Run every job; a failure sends the job to the back of the queue and
        it is retried forever.  Stops when the queue drains or on Ctrl-C, after
        which `report` holds the OK results and any still-pending jobs.  With
        tqdm installed shows an overall bar (files) + a per-file byte bar; the
        agent also displays the current file/result on the target screen."""
        use_bars = progress and tqdm is not None
        say = (
            (lambda s: tqdm.write(s)) if use_bars else (lambda s: print(s, flush=True))
        )
        total_files = len(jobs)
        total_bytes = self._summary(jobs)  # host print + fitted target summary
        done_bytes = 0
        dq: deque[_Job] = deque(jobs)
        done = 0
        overall = (
            tqdm(total=total_files, position=0, unit="file", desc="overall", leave=True)
            if use_bars
            else None
        )
        try:
            while dq:
                job = dq.popleft()
                fbar = None
                if use_bars:
                    fbar = tqdm(
                        total=job.size,  # may be None (single download) -> count-up
                        position=1,
                        unit="B",
                        unit_scale=True,
                        leave=False,
                        desc=str(job.dos_path).rsplit("\\", 1)[-1],
                    )
                # NB: `if fbar` would call tqdm.__bool__, which raises when total is
                # None -> use identity checks instead.
                on_chunk = (lambda n: fbar.update(n)) if fbar is not None else None
                try:
                    nbytes, secs = job.run(self, on_chunk)
                except KeyboardInterrupt:
                    if fbar is not None:
                        fbar.close()
                    dq.appendleft(job)
                    raise
                except Exception as e:  # noqa: BLE001
                    if fbar is not None:
                        fbar.close()
                    job.attempts += 1
                    job.last_error = str(e)
                    say(f"  RETRY[{job.attempts}] {job.label}: {e}")
                    dq.append(job)
                    continue
                if fbar is not None:
                    fbar.close()
                kbs = (nbytes / secs / 1024.0) if secs > 0 else 0.0
                report.record_ok(job, nbytes, secs)
                done += 1
                done_bytes += job.size if job.size is not None else nbytes
                # one fixed-width line that overwrites itself on the target (CR)
                line = progress_line(
                    str(job.dos_path),  # full name+path
                    job.size if job.size is not None else nbytes,
                    done_bytes,
                    total_bytes,
                )
                self._safe_raw(b"\r" + line.encode("ascii", "replace"))
                if overall is not None:
                    overall.update(1)
                say(f"  OK   {job.label}  {nbytes}B {secs:.2f}s {kbs:.1f}KB/s")
        except KeyboardInterrupt:
            say("\n[interrupted] stopping; reporting pending files")
            report.record_pending(list(dq))
        finally:
            if overall is not None:
                overall.close()

    # tree operations ---------------------------------------------------------
    def _plan_upload(self, root: Path, dos_base: str = "") -> list[_Job]:
        """Map a local tree to structure-preserving 8.3 DOS paths (per-directory
        collision sets) and build one upload job per file.  `dos_base` (e.g.
        "UP") nests the whole tree under one DOS directory."""
        root = Path(root)
        taken: dict[str, set] = {}  # dos-parent -> used 8.3 names
        dirmap: dict[Path, str] = {Path(): dos_base}
        for d in sorted(
            (p for p in root.rglob("*") if p.is_dir()),
            key=lambda p: len(p.relative_to(root).parts),
        ):
            rel = d.relative_to(root)
            parent = dirmap[rel.parent]
            name = to_83(d.name, taken.setdefault(parent, set()))
            dirmap[rel] = (parent + "\\" + name) if parent else name
        jobs: list[_Job] = []
        for f in sorted(p for p in root.rglob("*") if p.is_file()):
            rel = f.relative_to(root)
            parent = dirmap[rel.parent]
            name = to_83(f.name, taken.setdefault(parent, set()))
            dos = (parent + "\\" + name) if parent else name
            jobs.append(_Job("up", f, dos, f.stat().st_size))
        return jobs

    def upload_tree(
        self, root: Path, report: TransferReport | None = None, dos_base: str = ""
    ) -> TransferReport:
        report = report or TransferReport()
        self.run_queue(self._plan_upload(root, dos_base), report)
        return report

    def _walk_remote(self, remote_dir: str, local_dir: Path, jobs: list[_Job]) -> None:
        spec = (remote_dir + "\\*.*") if remote_dir else "*.*"
        for name, attr, size, mtime in self.list_dir(spec):
            if name in (".", ".."):
                continue
            rpath = (remote_dir + "\\" + name) if remote_dir else name
            if attr & 0x10:  # subdirectory
                self._walk_remote(rpath, local_dir / name, jobs)
            else:
                jobs.append(_Job("down", local_dir / name, rpath, size, mtime))

    def download_tree(
        self, remote_dir: str, local_dir: Path, report: TransferReport | None = None
    ) -> TransferReport:
        report = report or TransferReport()
        jobs: list[_Job] = []
        self._walk_remote(remote_dir, Path(local_dir), jobs)
        self.run_queue(jobs, report)
        return report

    def upload_file_chunked(
        self, local: Path, dos_path: str, tries: int = 200,
        on_chunk: Callable[[int], None] | None = None,
    ) -> int:
        """Upload a file with T_PWRITE, one addressed chunk at a time.

        WHY THIS EXISTS, AND WHEN TO PREFER IT
        --------------------------------------
        T_OPEN/T_DATA has no offsets: DATA packets are positional, so ONE lost
        or damaged frame means the host has to restart the whole file.  On a
        lossy link that is not a slow transfer, it is an impossible one.

        Measured on the Pocket8086 (Windows 3.00 real mode, 8086, 9600 baud):
        eleven minutes of uploading never got past 15 KB, because every restart
        was followed by another lost frame -- and one run had earlier done the
        same 23 KB in 31 s, which is what a race looks like.  Through T_PWRITE
        the same file went across at 47 B/s with several lost frames, each
        costing 128 bytes instead of the whole file.

        T_PWRITE also creates the file (offset 0, no bytes) and needs no record
        table, so an interrupted upload of this kind cannot latch a slot.

        The trade-off is round trips: one packet per CHUNK, so this is slower
        than T_OPEN/T_DATA on a clean link.  Use it when the link is not clean
        -- `--chunked` on the command line does exactly that."""
        data = Path(local).read_bytes()
        create = (0).to_bytes(4, "little") + dos_path.encode() + b"\0"
        if self.xact(T_PWRITE, create) != b"\x00":
            raise OSError(f"cannot create {dos_path}")
        off, fails = 0, 0
        while off < len(data):
            piece = data[off : off + CHUNK]
            payload = off.to_bytes(4, "little") + dos_path.encode() + b"\0" + piece
            try:
                st = self.xact(T_PWRITE, payload)
            except OSError:
                fails += 1
                if fails > tries:
                    raise OSError(
                        f"giving up on {dos_path} at offset {off}") from None
                continue
            if st != b"\x00":
                raise OSError(f"{dos_path} refused at offset {off}")
            off += len(piece)
            fails = 0
            if on_chunk:
                on_chunk(len(piece))
        return off

    def upload_file(
        self, local: Path, dos_path: str, report: TransferReport | None = None
    ) -> TransferReport:
        report = report or TransferReport()
        self.run_queue(
            [_Job("up", local, dos_path, Path(local).stat().st_size)], report
        )
        return report

    def download_file(
        self, remote_path: str, local: Path, report: TransferReport | None = None
    ) -> TransferReport:
        report = report or TransferReport()
        self.run_queue([_Job("down", local, remote_path)], report)
        return report

    def quit(self) -> None:
        with contextlib.suppress(OSError):
            self.xact(T_QUIT)


class SerialTransport:
    """Transport over a real serial port (pyserial), for talking to actual
    vintage hardware.  Matches the .send()/.read_until() API that Link uses."""

    def __init__(self, port: str, baud: int = 9600) -> None:
        import serial  # pyserial; only needed for real hardware

        self.s = serial.Serial(port, baud, timeout=0.1)

    def send(self, data: bytes) -> None:
        self.s.write(data)
        self.s.flush()

    def read_until(self, term: bytes, timeout: float = 5.0) -> bytes:
        end = time.time() + timeout
        out = bytearray()
        while time.time() < end:
            b = self.s.read(1)
            if b:
                out += b
                if out.endswith(term):
                    break
        return bytes(out)


class SocketTransport:
    """Transport over a socket — used to talk to an emulator whose serial port
    is exposed as a Unix socket (QEMU `-serial unix:...,server=on`) or TCP
    (`-serial tcp:...,server,nowait`).  Same .send()/.read_until() API as the
    others."""

    def __init__(self, sock: socket.socket) -> None:
        self.s = sock
        self._timeout_cls = socket.timeout

    @classmethod
    def unix(cls, path: str) -> Self:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.connect(path)
        return cls(s)

    @classmethod
    def tcp(cls, host: str, port: int) -> Self:
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.connect((host, port))
        return cls(s)

    def send(self, data: bytes) -> None:
        self.s.sendall(data)

    def read_until(self, term: bytes, timeout: float = 5.0) -> bytes:
        self.s.settimeout(timeout)
        out = bytearray()
        try:
            while not out.endswith(term):
                ch = self.s.recv(1)
                if not ch:
                    break
                out += ch
        except self._timeout_cls:
            pass
        return bytes(out)


def _cli(argv: list[str]) -> int:
    import argparse

    ap = argparse.ArgumentParser(description="pyc serial file transfer (host side)")
    ap.add_argument("--port", help="real serial device, e.g. /dev/ttyUSB0 or COM3")
    ap.add_argument(
        "--socket", help="emulator serial as a Unix socket, e.g. /tmp/pyc_xfer.sock"
    )
    ap.add_argument("--tcp", help="emulator serial as host:port, e.g. localhost:4555")
    ap.add_argument("--baud", type=int, default=9600)
    ap.add_argument("--pace", type=float, default=None,
                    help="seconds to wait between packets (default: automatic --"
                         " 0.02 at 9600 or slower on a real port, 0 otherwise; "
                         "see DEFAULT_PACE in this file)")
    ap.add_argument("--report", help="also write the transfer report to this file")
    ap.add_argument(
        "--selftest", action="store_true", help="run codec self-test and exit"
    )
    sub = ap.add_subparsers(dest="cmd")
    pu = sub.add_parser("upload", help="upload file(s) or directory tree")
    pu.add_argument("--chunked", action="store_true",
                    help="upload with T_PWRITE (addressed chunks) instead of "
                         "T_OPEN/T_DATA: survives a lost frame, because a "
                         "failure costs one 128-byte chunk instead of the "
                         "whole file.  Use it on a real serial link.")
    pu.add_argument("paths", nargs="+")
    pd = sub.add_parser("download", help="download a remote file or directory tree")
    pd.add_argument("remote", help="remote 8.3 path; '' or a dir lists & pulls a tree")
    pd.add_argument("local", help="local destination file or directory")
    pd.add_argument(
        "--tree",
        action="store_true",
        help="treat 'remote' as a directory and download it recursively",
    )
    pl = sub.add_parser("dir", help="list files on the target (DOS-style)")
    pl.add_argument(
        "path",
        nargs="?",
        default="",
        help="e.g. A:, C:\\DOS, a *.* spec, or '' for the current dir",
    )
    pl.add_argument(
        "-r",
        "--recursive",
        action="store_true",
        help="recurse into subdirectories (like dir /s)",
    )
    sub.add_parser("quit", help="tell the agent to exit")
    # --- protocol v2 (XC.COM agent only) --------------------------------
    pe = sub.add_parser("exec", help="run a command on the target (XC.COM)")
    pe.add_argument("command", help='command line, e.g. "DIR" or "TYPE A:\\README.TXT"')
    pe.add_argument("--capture", help="write the captured output to this file")
    pe.add_argument("--echo", action="store_true", help="also show it on the DOS screen")
    pe.add_argument("--timeout", type=float, default=120.0,
                    help="give up after this many seconds (default 120)")
    pc = sub.add_parser(
        "setclock", help="set the target's date and time (WINX agents)")
    pc.add_argument("when", nargs="?", default="now",
                    help="'now' (default) or an explicit 'YYYY-MM-DD HH:MM[:SS]'")
    pr2 = sub.add_parser(
        "reexec",
        help="WINX: replace the agent with a new build and restart it")
    pr2.add_argument("name", help="file already on the target, e.g. WINXNEW.EXE")
    pt2 = sub.add_parser("tramp", help="WINX: upload and run a machine-code block")
    pt2.add_argument("action", choices=["load", "call"],
                     help="load a block, or call the loaded one")
    pt2.add_argument("file", nargs="?", help="block to load (flat binary)")
    pt2.add_argument("--frames", type=int, default=1,
                     help="max frames the block may handle (default 1)")
    pi = sub.add_parser("info", help="print the agent banner (XC.COM)")
    ps = sub.add_parser("screen", help="capture the target's screen or memory")
    ps.add_argument("output", nargs="?", help="output file (.png or .txt; default stdout)")
    ps.add_argument("--mode", default="text",
                    choices=["text", "chars", "memory", "report", "hex"])
    ps.add_argument("--seg", default="B800", help="segment for --mode memory")
    ps.add_argument("--off", default="0", help="offset for --mode memory")
    ps.add_argument("--len", default="4000", help="length for --mode memory")
    ps.add_argument("--cols", type=int, default=80)
    ps.add_argument("--rows", type=int, default=25)
    ps.add_argument("--scale", type=int, default=2)
    pimg = sub.add_parser("image", help="pull raw sectors to a disk image (XC.COM)")
    pimg.add_argument("drive", help="DOS drive letter, e.g. A")
    pimg.add_argument("output", help="image file to write")
    pimg.add_argument("--sectors", type=int, default=2880,
                      help="number of 512-byte sectors (default 2880 = 1.44 MB)")
    pimg.add_argument("--first", type=int, default=0, help="first logical sector")
    pr = sub.add_parser("reboot", help="reset the target (XC.COM, protocol v3)")
    pr.add_argument("--cold", action="store_true", help="cold boot instead of warm")
    pr.add_argument("--wait", action="store_true",
                    help="wait until the agent answers again")
    pr.add_argument("--timeout", type=float, default=90.0,
                    help="how long --wait waits (default 90s)")
    pt = sub.add_parser("tsr", help="resident-mode control (XC.COM)")
    pt.add_argument("--status", action="store_true", help="report resident state")
    pt.add_argument("--install", action="store_true", help="install resident")
    pt.add_argument("--unload", action="store_true", help="unload resident")
    args = ap.parse_args(argv)

    if args.selftest or not args.cmd:
        _selftest()
        if not args.cmd:
            return 0
    if args.socket:
        transport = SocketTransport.unix(args.socket)
    elif args.tcp:
        host, _, port = args.tcp.rpartition(":")
        transport = SocketTransport.tcp(host, int(port))
    elif args.port:
        transport = SerialTransport(args.port, args.baud)
    else:
        ap.error("one of --port / --socket / --tcp is required")
    # Pace automatically on a real serial port at a slow line speed: that is the
    # combination that overruns a polling agent on an 8086.  Everything else --
    # a socket to an emulator, a pty under Wine -- gets no delay.
    if args.pace is None:
        real_port = bool(args.port or args.tcp)
        pace = DEFAULT_PACE_REAL if (real_port and args.baud <= 19200) else 0.0
    else:
        pace = args.pace
    link = Link(transport, pace=pace)
    link.query_version()  # detect v1 date/time support (old agents -> v0)
    report = TransferReport()
    if args.cmd == "upload" and args.chunked:
        rc = 0
        for src in args.paths:
            dst = Path(src).name.upper()
            try:
                n = link.upload_file_chunked(Path(src), dst)
                print(f"{src} -> {dst}: {n} B (chunked, verified by read-back)")
                back = bytearray()
                while True:
                    payload = len(back).to_bytes(4, "little") \
                        + CHUNK.to_bytes(2, "little") + dst.encode()
                    r = link.xact(T_PREAD, payload)
                    if not r:
                        break
                    back += r
                same = bytes(back) == Path(src).read_bytes()
                print(f"   read back {len(back)} B: "
                      f"{'IDENTICAL' if same else 'MISMATCH'}")
                if not same:
                    rc = 1
            except OSError as exc:
                print(f"{src} -> {dst}: {exc}", file=sys.stderr)
                rc = 1
        return rc
    if args.cmd == "upload":
        taken: set[str] = set()
        for p in args.paths:
            path = Path(p)
            if path.is_dir():
                link.upload_tree(path, report)
            else:
                link.upload_file(path, to_83(path.name, taken), report)
    elif args.cmd == "download":
        if args.tree:
            link.download_tree(args.remote, Path(args.local), report)
        else:
            link.download_file(args.remote, Path(args.local), report)
    elif args.cmd == "dir":
        link.print_dir(args.path, args.recursive)
        return 0
    elif args.cmd == "quit":
        link.quit()
        return 0
    elif args.cmd == "info":
        print(link.info())
        return 0
    elif args.cmd == "exec":
        # A command that takes longer than one frame deadline must not look like
        # a dead link: WINX's T_EXEC blocks its message loop for the whole
        # command (Win16 has no non-blocking spawn-with-stdout), so the wait for
        # the first DATA packet is the command's own run time.  `--timeout` was
        # parsed but never applied here until now, which made a slow command
        # fail after the link's default 3 s.
        if args.timeout:
            link.timeout = float(args.timeout)
        try:
            out, status = link.exec(args.command, 1 if args.echo else 0)
        except OSError as exc:
            print(f"exec failed: {exc}", file=sys.stderr)
            return 1
        sys.stdout.buffer.write(out)
        sys.stdout.flush()
        if args.capture:
            Path(args.capture).write_bytes(out)
        print(f"\n[exit code {status & 0x7FFF}"
              f"{', output truncated' if status & EOF_TRUNC else ''}]", file=sys.stderr)
        return 0
    elif args.cmd == "reexec":
        try:
            link.reexec(args.name)
        except OSError as exc:
            print(f"reexec failed: {exc}", file=sys.stderr)
            return 1
        print(f"hand-over started: {args.name} is now the running agent")
        # Wait for the NEW agent rather than assuming.  The old one owns the
        # port until it has finished quitting, so an attempt can fail for a
        # while -- and every transport must be closed again, or a Unix-socket
        # bench (backlog of one) never accepts the next connect and a working
        # hand-over looks dead.
        print("waiting for the new agent ...")
        for _ in range(30):
            time.sleep(2)
            fresh = None
            try:
                fresh = Link(SerialTransport(args.port, args.baud), pace=0.0)
                if fresh.query_version():
                    print(f"agent is back, protocol v{fresh.proto_version}")
                    return 0
            except OSError:
                pass
            finally:
                if fresh is not None:
                    with contextlib.suppress(Exception):
                        fresh.t.s.close()
        print("the agent did not come back; check the machine", file=sys.stderr)
        return 1
    elif args.cmd == "tramp":
        if args.action == "load":
            if not args.file:
                print("tramp load needs a file", file=sys.stderr)
                return 2
            code = Path(args.file).read_bytes()
            if len(code) > 512:
                print(f"block is {len(code)} B, limit is 512", file=sys.stderr)
                return 2
            st = link.tramp_load(code)
            why = Link.TRAMP_STATUS.get(st, f"unknown status {st}")
            print(f"{len(code)} B: {why}")
            # Status 2 is a fact about the machine, not a fault, so say so and
            # do not pretend it is an error the caller can fix by retrying.
            return 0 if st == 0 else 1
        frames = link.tramp_call(args.frames)
        print(f"the block handled {frames} frame(s)")
        return 0 if frames else 1
    elif args.cmd == "setclock":
        if args.when == "now":
            when = datetime.datetime.now()  # noqa: DTZ005 - local time by definition
        else:
            for fmt in ("%Y-%m-%d %H:%M:%S", "%Y-%m-%d %H:%M"):
                try:
                    when = datetime.datetime.strptime(args.when, fmt)  # noqa: DTZ007
                    break
                except ValueError:
                    continue
            else:
                print(f"cannot parse {args.when!r}; use YYYY-MM-DD HH:MM[:SS]",
                      file=sys.stderr)
                return 2
        code = link.setclock(when)
        what = {0: "date and time set",
                1: "the target refused the DATE (nothing stored)",
                2: "the target refused the TIME (nothing stored)",
                3: "the target refused both date and time"
                }.get(code, f"status {code}")
        print(f"{when:%Y-%m-%d %H:%M:%S} -> {what}")
        return 0 if code == 0 else 1
    elif args.cmd == "screen":
        import screen as screenmod

        if args.mode == "memory":
            seg = int(str(args.seg), 16) if not str(args.seg).startswith("0x") \
                else int(str(args.seg), 16)
            off = int(str(args.off), 0) if not str(args.off).startswith("0x") \
                else int(str(args.off), 16)
            ln = int(str(args.len), 0) if not str(args.len).startswith("0x") \
                else int(str(args.len), 16)
            raw, _ = link.screen(1, seg, off, ln)
            text = screenmod.hexdump(raw, base=off)
        elif args.mode == "report":
            raw, _ = link.screen(2)
            print(raw.decode("ascii", "replace"))
            return 0
        elif args.mode == "chars":
            # Characters only: one byte per cell, so half the bytes on the wire.
            # Colour/attributes are dropped -- all that is needed to check text.
            raw, _ = link.screen(4)
            text = screenmod.chars_to_text(raw, args.cols, args.rows)
        else:
            raw, _ = link.screen(0)
            if args.mode == "hex":
                text = screenmod.hexdump(raw)
            else:
                text = screenmod.to_text(raw, args.cols, args.rows)
        if args.output and args.output.lower().endswith(".png"):
            screenmod.to_png(raw, Path(args.output), args.cols, args.rows, args.scale)
            print(f"wrote {args.output} ({len(raw)} bytes captured)", file=sys.stderr)
            return 0
        if args.output:
            Path(args.output).write_text(text + "\n")
            print(f"wrote {args.output}", file=sys.stderr)
            return 0
        print(text)
        return 0
    elif args.cmd == "image":
        import time as _time

        drive = (args.drive.upper()[:1] or "A")
        idx = ord(drive) - ord("A")
        out = bytearray()
        t0 = _time.time()
        try:
            for i in range(args.sectors):
                out += link.sector(idx, args.first + i, 1)
                if (i + 1) % 16 == 0 or i + 1 == args.sectors:
                    done = i + 1
                    el = max(_time.time() - t0, 1e-6)
                    eta = (args.sectors - done) * el / done
                    print(f"\r{done}/{args.sectors} sectors  "
                          f"{done * 512 / el / 1024:.2f} KB/s  ETA {fmt_dur(eta)}   ",
                          end="", file=sys.stderr, flush=True)
        except KeyboardInterrupt:
            print("\ninterrupted", file=sys.stderr)
        Path(args.output).write_bytes(bytes(out))
        print(f"\nwrote {args.output} ({len(out)} bytes)", file=sys.stderr)
        return 0
    elif args.cmd == "reboot":
        ok = link.reboot(cold=args.cold, wait=args.wait, timeout=args.timeout)
        if args.wait:
            print("agent is back" if ok else "agent did NOT come back", file=sys.stderr)
        else:
            print("reboot requested", file=sys.stderr)
        return 0 if ok else 1
    elif args.cmd == "tsr":
        action = 1 if args.install else (2 if args.unload else 0)
        st, desc = link.tsr(action)
        print(f"status={st} {desc}")
        return 0
    text = report.render()
    print(text)
    if args.report:
        Path(args.report).write_text(text + "\n")
    return 0


def _selftest() -> None:
    # self-test of the pure-Python codec layer (no hardware needed)
    for sample in [b"", b"\x00", b"hello", b"\x00\x00a\x00", bytes(range(256)) * 2]:
        assert cobs_decode(cobs_encode(sample)) == sample, sample
    t: set[str] = set()
    assert to_83("Makefile", t) == "MAKEFILE"
    assert to_83("a_very_long_name.text", t) == "A_VERY~1.TEX"
    assert to_83("a_very_long_other.txt", t) == "A_VERY~1.TXT"  # diff ext -> ~1 ok
    assert to_83("a_very_long_name.text", t) == "A_VERY~2.TEX"  # same -> next ~N
    assert to_83("résumé.DOCX", t) == "R_SUM_.DOC"  # non-ASCII -> '_'
    p = parse_packet(make_frame(T_DATA, 7, b"abc")[:-1])
    assert p == (T_DATA, 7, b"abc"), p
    print("host.py self-test OK")


if __name__ == "__main__":
    sys.exit(_cli(sys.argv[1:]))
