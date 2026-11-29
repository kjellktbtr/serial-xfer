#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Decode a screen capture from the Windows agent (WINX.EXE) to PNG.

The agent captures at the card's native depth (4 bpp on a Windows 3.0 VGA), so a
640x480 frame is 150 KB rather than 900 KB -- the machine has 1 MB of RAM and
cannot hold a 24 bpp frame at all.  Each row is then PackBits (TIFF 32773)
encoded, which suits a Windows screen well: most bytes are 0xFF because they are
two pixels of the desktop background.

File layout ("SHOT.RLE"), little-endian:

    "WXR1"  width(2) height(2) bpp(2) rows(2)
            raw_bytes(4)  red(1) green(1) blue(1) reserved(1)     = 20 bytes
    then `rows` blocks:  compressed_len(2) + PackBits data

Each block is one row, so a damaged block cannot desynchronise the rest.  Rows
in the file are in DIB order, i.e. bottom-up.

Usage:
    python winx_screen.py SHOT.RLE shot.png
    python winx_screen.py SHOT.RLE --dump shot.gray     # raw indices, top-down
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path

HEADER = 20
MAGIC = b"WXR1"


def unpackbits(data: bytes, expect: int) -> bytes:
    """PackBits / TIFF 32773 decoder (Apple RLE)."""
    out = bytearray()
    i = 0
    while i < len(data) and len(out) < expect:
        n = data[i]
        i += 1
        if n < 128:                      # copy n+1 literal bytes
            count = n + 1
            out += data[i:i + count]
            i += count
        elif n > 128:                    # repeat next byte 257-n times
            count = 257 - n
            if i >= len(data):
                raise ValueError("truncated run")
            out += data[i:i + 1] * count
            i += 1
        # n == 128 is a no-op
    if len(out) != expect:
        raise ValueError(f"row decoded to {len(out)} bytes, expected {expect}")
    return bytes(out)


def parse(raw: bytes) -> dict:
    if raw[:4] != MAGIC:
        raise ValueError(f"not a {MAGIC!r} capture (got {raw[:4]!r})")
    w, h, bpp, rows = struct.unpack_from("<HHHH", raw, 4)
    raw_bytes = struct.unpack_from("<I", raw, 12)[0]
    red, green, blue = raw[16], raw[17], raw[18]
    bpl = ((w * bpp + 31) // 32) * 4
    if rows != h:
        raise ValueError(f"row count {rows} != height {h}")

    pos = HEADER
    lines: list[bytes] = []
    for y in range(h):
        if pos + 2 > len(raw):
            raise ValueError(f"truncated at row {y}")
        (clen,) = struct.unpack_from("<H", raw, pos)
        pos += 2
        block = raw[pos:pos + clen]
        pos += clen
        lines.append(unpackbits(block, bpl))

    # the file is bottom-up; return top-down for rendering
    pixels = b"".join(reversed(lines))
    return {
        "width": w, "height": h, "bpp": bpp, "bpl": bpl,
        "raw_bytes": raw_bytes, "weights": (red, green, blue),
        "pixels": pixels, "compressed": len(raw),
    }


def to_image(info: dict):
    """Build a Pillow image: 4 bpp becomes the 16-colour VGA palette."""
    from PIL import Image  # noqa: PLC0415

    w, h, bpp, bpl = info["width"], info["height"], info["bpp"], info["bpl"]
    pix = info["pixels"]

    if bpp == 4:
        # expand nibbles to one byte per pixel, then let Pillow apply the palette
        out = bytearray(w * h)
        for y in range(h):
            row = pix[y * bpl:(y + 1) * bpl]
            o = y * w
            for x in range(w // 2):
                b = row[x]
                out[o + x * 2] = b >> 4
                out[o + x * 2 + 1] = b & 0x0F
        img = Image.frombytes("P", (w, h), bytes(out))
        img.putpalette(bytes(VGA_PALETTE))
        return img.convert("RGB")
    if bpp == 8:
        img = Image.frombytes("P", (w, h), pix[:w * h])
        return img.convert("RGB")
    raise ValueError(f"{bpp} bpp captures are not produced by WINX.EXE")


# Standard VGA text-mode DAC palette.  Which 16 colours the *indices* mean
# depends on the driver, but this is the common map and is close enough to read
# a screenshot by; the exact weights are in the file header for a sanity check.
VGA_PALETTE = [
    0, 0, 0,       85, 0, 0,      0, 85, 0,      85, 85, 0,
    0, 0, 85,      85, 0, 85,     0, 85, 85,     85, 85, 85,
    170, 170, 170, 255, 85, 85,   85, 255, 85,   255, 255, 85,
    85, 85, 255,   255, 85, 255,  85, 255, 255,  255, 255, 255,
]


def describe(raw: bytes) -> str:
    i = parse(raw)
    ratio = i["raw_bytes"] / i["compressed"] if i["compressed"] else 0
    return (
        f'{i["width"]}x{i["height"]} at {i["bpp"]} bpp, '
        f'{i["compressed"]:,} B compressed from {i["raw_bytes"]:,} B '
        f'({ratio:.1f}:1)'
    )


def main(argv: list[str]) -> int:
    import argparse

    ap = argparse.ArgumentParser(description="decode a WINX.EXE screen capture")
    ap.add_argument("input", help="SHOT.RLE")
    ap.add_argument("output", nargs="?", help="PNG to write")
    ap.add_argument("--dump", help="write the raw top-down pixel indices here")
    args = ap.parse_args(argv)

    raw = Path(args.input).read_bytes()
    print(describe(raw))
    info = parse(raw)
    if args.dump:
        Path(args.dump).write_bytes(info["pixels"])
        print(f"wrote {args.dump}")
    if args.output:
        img = to_image(info)
        out = Path(args.output)
        out.parent.mkdir(parents=True, exist_ok=True)
        img.save(out)
        print(f"wrote {out} ({img.size[0]}x{img.size[1]})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
