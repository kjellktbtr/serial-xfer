#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Decode a screen capture from the Windows agent (WINX.EXE) to PNG/TXT.

WINX.EXE reports the screen through GDI, not through the DOS text buffer, so a
capture is a bitmap of whatever Windows is displaying -- overlapping windows,
Program Manager, a DOS box -- rather than 80x25 character/attribute pairs.

Wire format (what T_SCREEN mode 0 streams, after the header WINX.EXE prepends):

    "WXBM"  width(2 LE) height(2 LE) bytes_per_line(2 LE)
            bpp(2 LE) planes(2 LE) reserved(4)      = 16 bytes
    then height * bytes_per_line bytes of bottom-up RGB triples (bpp == 24)

Use:
    python winx_screen.py capture.bin shot.png
    python winx_screen.py --raw shot.bin shot.png      # no 16-byte header
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path

HEADER = 16
MAGIC = b"WXBM"


def parse(raw: bytes) -> tuple[int, int, int, int, bytes]:
    """Return (width, height, bytes_per_line, bpp, pixel_data)."""
    if raw[:4] == MAGIC:
        w, h, bpl, bpp, planes = struct.unpack_from("<HHHHH", raw, 4)
        if planes != 1:
            raise ValueError(f"unsupported plane count {planes}")
        return w, h, bpl, bpp, raw[HEADER:]
    raise ValueError(f"missing {MAGIC!r} header (first 4 bytes: {raw[:4]!r})")


def to_png(raw: bytes, out: Path) -> tuple[int, int]:
    """Write the bitmap as a PNG. Needs Pillow."""
    from PIL import Image  # noqa: PLC0415

    w, h, bpl, bpp, pix = parse(raw)
    if bpp != 24:
        raise ValueError(f"only 24 bpp is produced, got {bpp}")

    # DIB rows are bottom-up and BGR; Pillow wants top-down RGB.  Decode with
    # the stride first and flip exactly once -- passing -1 to frombytes flips
    # as well, which cancels the flip and silently reverses the picture.
    img = Image.frombytes("RGB", (w, h), pix[: bpl * h], "raw", "BGR", bpl)
    img = img.transpose(Image.FLIP_TOP_BOTTOM)
    out.parent.mkdir(parents=True, exist_ok=True)
    img.save(out)
    return w, h


def describe(raw: bytes) -> str:
    """Human-readable summary, useful when there is no Pillow around."""
    w, h, bpl, bpp, pix = parse(raw)
    return (
        f"header {HEADER} B, {w}x{h} at {bpp} bpp, {bpl} bytes/line, "
        f"{len(pix)} bytes of pixel data (expected {bpl * h})"
    )


def main(argv: list[str]) -> int:
    import argparse

    ap = argparse.ArgumentParser(description="decode a WINX.EXE screen capture")
    ap.add_argument("input", help="raw capture bytes")
    ap.add_argument("output", nargs="?", help="PNG to write (default: describe only)")
    args = ap.parse_args(argv)

    raw = Path(args.input).read_bytes()
    print(describe(raw))
    if args.output:
        w, h = to_png(raw, Path(args.output))
        print(f"wrote {args.output} ({w}x{h})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
