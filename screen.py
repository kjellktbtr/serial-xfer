#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 Kjell Kristian Grane Torgersen
"""Render a captured DOS text screen (character/attribute pairs) to TXT or PNG.

The agent (XC.COM) streams the raw bytes of the active text-mode page, two
bytes per cell: character in CP437, then the attribute (bits 0-3 foreground,
4-6 background, bit 7 blink/intensity).  This module turns that into a
readable text dump and, with Pillow, a PNG that looks like the screen.

Standalone use:
    python screen.py SCREEN.BIN OUT.PNG [--cols 80 --rows 25 --scale 2]
"""

from __future__ import annotations

import sys
from pathlib import Path

# CP437 upper half (0x80-0xFF); the lower half is ASCII except a few glyphs.
CP437_HIGH = (
    "ÇüéâäàåçêëèïîìÄÅÉæÆôöòûùÿÖÜ¢£¥₧ƒáíóúñÑªº¿⌐¬½¼¡«»"
    "░▒▓│┤╡╢╖╕╣║╗╝╜╛┐└┴┬├─┼╞╟╚╔╩╦╠═╬╧╨╤╥╙╘╒╓╫╪┘┌█▄▌▐▀"
    "αßΓπΣσµτΦΘΩδ∞φε∩≡±≥≤⌠⌡÷≈°∙·√ⁿ²■\u00a0"
)
CP437 = "".join(chr(i) for i in range(32)) + "".join(chr(i) for i in range(32, 127)) \
    + "⌂" + CP437_HIGH
assert len(CP437) == 256, len(CP437)

# 16-colour DOS palette (CGA/EGA, the classic values)
PALETTE = [
    (0, 0, 0), (0, 0, 170), (0, 170, 0), (0, 170, 170),
    (170, 0, 0), (170, 0, 170), (170, 85, 0), (170, 170, 170),
    (85, 85, 85), (85, 85, 255), (85, 255, 85), (85, 255, 255),
    (255, 85, 85), (255, 85, 255), (255, 255, 85), (255, 255, 255),
]


def cells(raw: bytes, cols: int = 80, rows: int = 25) -> list[list[tuple[str, int]]]:
    """Split a raw screen page into rows of (char, attribute) cells."""
    out = []
    for r in range(rows):
        row = []
        for c in range(cols):
            o = (r * cols + c) * 2
            if o + 1 >= len(raw):
                row.append((" ", 0x07))
                continue
            ch = CP437[raw[o]]
            row.append((ch, raw[o + 1]))
        out.append(row)
    return out


def to_text(raw: bytes, cols: int = 80, rows: int = 25) -> str:
    """Plain-text rendering: trailing blanks trimmed, line endings preserved."""
    lines = []
    for row in cells(raw, cols, rows):
        lines.append("".join(ch for ch, _ in row).rstrip())
    return "\n".join(lines)


def chars_to_text(raw: bytes, cols: int = 80, rows: int = 25) -> str:
    """Render a character-only capture (mode 4: one byte per cell, no
    attributes).  Trailing blanks are trimmed, like a `dir` on the screen."""
    lines = []
    for r in range(rows):
        row = raw[r * cols:(r + 1) * cols]
        lines.append("".join(CP437[b] for b in row).rstrip())
    return "\n".join(lines)


def to_ansi(raw: bytes, cols: int = 80, rows: int = 25) -> str:
    """ANSI rendering: colours are approximated from the DOS attribute."""
    lines = []
    for row in cells(raw, cols, rows):
        line = []
        cur = None
        for ch, attr in row:
            fg = attr & 0x0F
            bg = (attr >> 4) & 0x07
            if (fg, bg) != cur:
                # map the DOS palette to the nearest of the 16 ANSI colours
                line.append(f"\x1b[0;38;5;{_ansi256(PALETTE[fg])};48;5;{_ansi256(PALETTE[bg])}m")
                cur = (fg, bg)
            line.append(ch)
        line.append("\x1b[0m")
        lines.append("".join(line).rstrip())
    return "\n".join(lines)


def _ansi256(rgb: tuple[int, int, int]) -> int:
    r, g, b = (v // 51 for v in rgb)
    return 16 + 36 * r + 6 * g + b


def to_png(raw: bytes, out: Path, cols: int = 80, rows: int = 25,
           scale: int = 2, font_path: str | None = None) -> Path:
    """Render the screen to a PNG using a monospace font (needs Pillow)."""
    from PIL import Image, ImageDraw, ImageFont  # lazily imported

    if font_path is None:
        for cand in (
            "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
            "/usr/share/fonts/dejavu/DejaVuSansMono.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        ):
            if Path(cand).exists():
                font_path = cand
                break
    if font_path is None:
        raise OSError("no monospace TTF found; pass --font")

    cell_w, cell_h = 8 * scale, 16 * scale
    font = ImageFont.truetype(font_path, 14 * scale)
    img = Image.new("RGB", (cols * cell_w, rows * cell_h), (0, 0, 0))
    draw = ImageDraw.Draw(img)
    for r, row in enumerate(cells(raw, cols, rows)):
        for c, (ch, attr) in enumerate(row):
            fg = PALETTE[attr & 0x0F]
            bg = PALETTE[(attr >> 4) & 0x07]
            x, y = c * cell_w, r * cell_h
            draw.rectangle([x, y, x + cell_w - 1, y + cell_h - 1], fill=bg)
            if ch != " ":
                draw.text((x + scale, y), ch, font=font, fill=fg)
    out.parent.mkdir(parents=True, exist_ok=True)
    img.save(out)
    return out


def hexdump(data: bytes, base: int = 0, width: int = 16) -> str:
    """Classic hex+ASCII dump for memory captures."""
    lines = []
    for off in range(0, len(data), width):
        chunk = data[off:off + width]
        hexpart = " ".join(f"{b:02X}" for b in chunk)
        txt = "".join(CP437[b] if 32 <= b < 127 else "." for b in chunk)
        lines.append(f"{base + off:04X}: {hexpart:<{width * 3}} {txt}")
    return "\n".join(lines)


def main(argv: list[str]) -> int:
    import argparse

    ap = argparse.ArgumentParser(description="render a captured DOS text screen")
    ap.add_argument("input", help="raw screen bytes (2 per cell: char, attr)")
    ap.add_argument("output", nargs="?", help="PNG/TXT output (default: stdout text)")
    ap.add_argument("--cols", type=int, default=80)
    ap.add_argument("--rows", type=int, default=25)
    ap.add_argument("--scale", type=int, default=2)
    ap.add_argument("--hex", action="store_true", help="hexdump instead of a screen")
    args = ap.parse_args(argv)

    raw = Path(args.input).read_bytes()
    if args.hex:
        text = hexdump(raw)
    elif args.output and args.output.lower().endswith(".png"):
        to_png(raw, Path(args.output), args.cols, args.rows, args.scale)
        print(f"wrote {args.output}")
        return 0
    else:
        text = to_text(raw, args.cols, args.rows)
    if args.output and not args.output.lower().endswith(".png"):
        Path(args.output).write_text(text + "\n")
        return 0
    print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
