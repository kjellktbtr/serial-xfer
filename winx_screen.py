#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Decode a screen capture from the Windows agent (WINX.EXE) to PNG.

The agent captures at the card's native depth (4 bpp on a Windows 3.0 VGA), so a
640x480 frame is 150 KB rather than 900 KB -- the machine has 1 MB of RAM and
cannot hold a 24 bpp frame at all.  Each row is then PackBits (TIFF 32773)
encoded, which suits a Windows screen well: most bytes are 0xFF because they are
two pixels of the desktop background.

File layout ("SHOT.RLE"), little-endian:

    "WXR2"  width(2) height(2) bpp(2) rows(2)
            raw_bytes(4)  ncol(2)  pad(2)                        = 20 bytes
    ncol*3 bytes of RGB palette (empty when bpp > 8)
    4 bpp  the VGA hardware palette, 8 bpp GDI's table, 16 bpp RGB555, no palette
    then `rows` blocks:  compressed_len(2) + PackBits data

Each block is one row, so a damaged block cannot desynchronise the rest.  Rows
in the file are in DIB order, i.e. bottom-up.

The palette is written by the agent because GDI's own table cannot be trusted
and, on a 24 bpp display, forcing 8 bpp *without* a colour table made GDI return
index 0 for every pixel -- a completely black capture.  "WXR1" (no palette, one
luma weight triple) is still accepted for files captured by older builds.

Usage:
    python winx_screen.py SHOT.RLE shot.png
    python winx_screen.py SHOT.RLE --dump shot.gray     # raw indices, top-down
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path

HEADER = 20
MAGIC = b"WXR2"
MAGIC_V1 = b"WXR1"   # older build: no palette, luma weights only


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
    if raw[:4] not in (MAGIC, MAGIC_V1):
        raise ValueError(f"not a {MAGIC!r} capture (got {raw[:4]!r})")
    w, h, bpp, rows = struct.unpack_from("<HHHH", raw, 4)
    raw_bytes = struct.unpack_from("<I", raw, 12)[0]
    bpl = ((w * bpp + 31) // 32) * 4
    if rows != h:
        raise ValueError(f"row count {rows} != height {h}")

    if raw[:4] == MAGIC_V1:
        weights = (raw[16], raw[17], raw[18])
        ncol = 0
        palette = [(i, i, i) for i in range(256)]
        pos = HEADER
    else:
        (ncol,) = struct.unpack_from("<H", raw, 16)
        weights = None
        pos = HEADER + ncol * 3
        pal = raw[HEADER:pos]
        if len(pal) != ncol * 3:
            raise ValueError("truncated palette")
        palette = [(pal[i * 3], pal[i * 3 + 1], pal[i * 3 + 2])
                   for i in range(ncol)]
        if ncol and ncol < 256:
            # pad a short table so 8 bpp indices always have a colour
            palette += [(0, 0, 0)] * (256 - ncol)

    lines: list[bytes] = []
    for y in range(h):
        if pos + 2 > len(raw):
            raise ValueError(f"truncated at row {y}")
        (clen,) = struct.unpack_from("<H", raw, pos)
        pos += 2
        block = raw[pos:pos + clen]
        if len(block) != clen:
            raise ValueError(f"truncated row {y}")
        pos += clen
        lines.append(unpackbits(block, bpl))

    # the file is bottom-up; return top-down for rendering
    pixels = b"".join(reversed(lines))
    return {
        "width": w, "height": h, "bpp": bpp, "bpl": bpl,
        "raw_bytes": raw_bytes, "weights": weights, "ncol": ncol,
        "palette": palette, "pixels": pixels, "compressed": len(raw),
    }


def to_image(info: dict):  # noqa: ANN201
    """Build a Pillow image using the palette stored in the file."""
    from PIL import Image

    w, h, bpp, bpl = info["width"], info["height"], info["bpp"], info["bpl"]
    pix = info["pixels"]

    if bpp == 4:
        # expand nibbles to one byte per pixel, then apply the file's palette
        out = bytearray(w * h)
        for y in range(h):
            row = pix[y * bpl:(y + 1) * bpl]
            o = y * w
            for x in range(w // 2):
                b = row[x]
                out[o + x * 2] = b >> 4
                out[o + x * 2 + 1] = b & 0x0F
            if w & 1:                    # last pixel of an odd-width row
                out[o + w - 1] = row[w // 2] >> 4
        img = Image.frombytes("P", (w, h), bytes(out))
        img.putpalette(bytes(c for rgb in info["palette"] for c in rgb))
        return img.convert("RGB")
    if bpp == 8:
        img = Image.frombytes("P", (w, h), pix[:w * h])
        img.putpalette(bytes(c for rgb in info["palette"] for c in rgb))
        return img.convert("RGB")
    if bpp == 16:
        # BI_RGB at 16 bpp is RGB555, little-endian: 0RRRRRGGGGGBBBBB.  A deep
        # display is captured this way on purpose -- no palette to get wrong.
        out = bytearray(w * h * 3)
        for y in range(h):
            row = pix[y * bpl:(y + 1) * bpl]
            for x in range(w):
                v = row[x * 2] | (row[x * 2 + 1] << 8)
                o = (y * w + x) * 3
                out[o] = ((v >> 10) & 0x1F) * 255 // 31
                out[o + 1] = ((v >> 5) & 0x1F) * 255 // 31
                out[o + 2] = (v & 0x1F) * 255 // 31
        return Image.frombytes("RGB", (w, h), bytes(out))
    raise ValueError(f"{bpp} bpp captures are not produced by WINX.EXE")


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
